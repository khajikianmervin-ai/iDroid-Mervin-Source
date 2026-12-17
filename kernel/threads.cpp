// SPDX-License-Identifier: GPL-3.0-or-later

#include "threads.h"

#include <linux/futex.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <new>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>

#include "commpage.h"
#include "darwin.h"
#include "log.h"
#include "proc.h"
#include "signals.h"
#include "vm.h"
#include "ipc.h"
#include "lock.h"
#include "kevent.h"


namespace idroid::threads {

Registration g_reg;
bool g_qos_nice = true;

namespace {
int g_base_nice = 0;         // the process's niceness at its start (inherited by forks)
bool g_nice_usable = false;  // qos_nice_init found it may go back to g_base_nice

// Milder than Android's own background (+10): XNU lends a waiter's QoS to the thread it waits
// on, which nothing here does, so a screen thread waiting on background work still gets it
// done at a third of a processor's share under full load, not a tenth.
constexpr int kNiceBackground = 6, kNiceUtility = 2;
// pthread_priority_t flags (XNU bsd/pthread/priority_private.h) and bsdthread_create flags
// (libpthread kern/kern_support.c).
constexpr uint32_t kPrioSchedPriFlag = 0x20000000u, kPrioCooperativeFlag = 0x08000000u,
                   kPrioEventManagerFlag = 0x02000000u, kPrioOverrideQosFlag = 0x00800000u,
                   kPthreadStartSetSched = 0x02000000u, kPthreadStartQosClass = 0x08000000u;
// RT computation bounds: 50 us .. 50 ms (XNU osfmk/kern/thread_policy.c).
constexpr uint32_t kMinRtQuantum = static_cast<uint32_t>((commpage::kFrequency * 50ull) / 1000000ull),
                   kMaxRtQuantum = static_cast<uint32_t>((commpage::kFrequency * 50ull) / 1000ull);
// THREAD_QOS_OVERRIDE_RESOURCE_WILDCARD (XNU osfmk/mach/thread_policy_private.h).
constexpr uint64_t kQosOverrideWildcard = ~uint64_t{0};
// Mach kern_return_t codes (XNU osfmk/mach/kern_return.h).
constexpr int kKernSuccess = 0, kKernProtectionFailure = 2, kKernInvalidArgument = 4,
              kKernNotSupported = 46, kKernPolicyStatic = 51;
// Latency/throughput QoS tier ranges (XNU osfmk/mach/task_policy.h).
constexpr uint32_t kLatencyQosTierMin = 0x00ff0001u, kLatencyQosTierMax = 0x00ff0006u,
                   kThroughputQosTierMin = 0x00fe0001u, kThroughputQosTierMax = 0x00fe0006u;

int32_t self_host_tid() { return static_cast<int32_t>(syscall(SYS_gettid)); }

struct PolicyLock {
  std::atomic<int32_t>& lock;
  bool drain;
  explicit PolicyLock(ThreadPolicy& p, bool drain_deferred = true)
      : lock(p.lock), drain(drain_deferred) {
    const int32_t tid = self_host_tid();
    int32_t zero = 0;
    while (!lock.compare_exchange_weak(zero, tid, std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
      zero = 0;
      sched_yield();
    }
  }
  ~PolicyLock() {
    lock.store(0, std::memory_order_seq_cst);
    if (drain && qos_refresh_take_deferred()) qos_nice_refresh_process();
  }
};

uint8_t decode_qos_mask(uint64_t pp, int shift) {
  if (pp & (kPrioSchedPriFlag | kPrioEventManagerFlag)) return 0;
  const uint32_t bits = static_cast<uint32_t>((pp >> shift) & 0x3fu);
  if (!bits) return 0;
  // XNU _pthread_priority_thread_qos_fast uses ffs (lowest set QoS bit).
  const uint32_t q = static_cast<uint32_t>(__builtin_ffs(static_cast<int>(bits)));
  return q <= 6 ? static_cast<uint8_t>(q) : 0;
}

bool decode_priority_to_qos(uint64_t pp, uint8_t* qos_out, int32_t* relpri_out) {
  const uint8_t qos = decode_qos_mask(pp, 8);
  if (!qos) return false;
  const int32_t rel = static_cast<int32_t>(static_cast<int8_t>(pp & 0xffu)) + 1;
  if (rel > 0 || rel < -15) return false;
  *qos_out = qos;
  *relpri_out = rel;
  return true;
}

void apply_nice_locked(ThreadHost* th) {
  if (!g_nice_usable || !th || th->policy.dead) return;
  const int delta = effective_nice_delta(th->policy, proc::bg_clamp_self());
  if (delta == th->policy.applied_nice) return;
  const int32_t tid = (th == current_guest_thread())
                          ? static_cast<int32_t>(syscall(SYS_gettid))
                          : __atomic_load_n(&th->host_tid, __ATOMIC_ACQUIRE);
  if (tid <= 0) return;
  if (setpriority(PRIO_PROCESS, static_cast<id_t>(tid), g_base_nice + delta) == 0)
    th->policy.applied_nice = delta;
}

void override_add_locked(ThreadPolicy& p, uint64_t resource, uint8_t qos) {
  if (p.dead || qos < 1 || qos > 6) return;
  int free_idx = -1;
  for (int i = 0; i < ThreadPolicy::kMaxOverrides; ++i) {
    auto& e = p.overrides[i];
    if (e.count > 0) {
      if (e.resource == resource) {
        if (e.count < UINT16_MAX) ++e.count;
        if (qos > e.qos) e.qos = qos;
        return;
      }
    } else if (free_idx < 0) {
      free_idx = i;
    }
  }
  for (auto* n = p.override_overflow; n; n = n->next) {
    if (n->entry.resource == resource) {
      if (n->entry.count < UINT16_MAX) ++n->entry.count;
      if (qos > n->entry.qos) n->entry.qos = qos;
      return;
    }
  }
  if (free_idx >= 0) {
    p.overrides[free_idx] = {resource, 1, qos, 0, 0};
  } else {
    p.override_overflow = new ThreadOverrideNode{{resource, 1, qos, 0, 0}, p.override_overflow};
  }
}

void override_end_locked(ThreadPolicy& p, uint64_t resource) {
  const bool wild = resource == kQosOverrideWildcard;
  for (auto& e : p.overrides) {
    if (e.count == 0) continue;
    if (wild || e.resource == resource) {
      if (--e.count == 0) e = {};
      if (!wild) return;
    }
  }
  for (ThreadOverrideNode** pp = &p.override_overflow; *pp;) {
    ThreadOverrideNode* cur = *pp;
    if (wild || cur->entry.resource == resource) {
      if (--cur->entry.count == 0) {
        *pp = cur->next;
        delete cur;
        if (!wild) return;
        continue;
      }
      if (!wild) return;
    }
    pp = &cur->next;
  }
}

void reset_worker_policy(ThreadHost* th, uint32_t qos, bool apply_nice = true, bool manager = false) {
  trap::iopol_reset_thread_after_fork();
  if (!th) return;
  PolicyLock h(th->policy);
  th->policy.free_overflow_unlocked();
  th->policy.base_qos = (!manager && qos <= 6) ? static_cast<uint8_t>(qos) : 0;
  th->policy.dispatch_override_qos = 0;
  th->policy.thread_bg_int = th->policy.thread_bg_ext = 0;
  th->policy.workq_worker = 1;
  th->policy.workq_manager = manager ? 1 : 0;
  th->policy.rt_policy = 0;
  th->policy.timeshare = 1;
  th->policy.importance = th->policy.qos_relpri = 0;
  th->policy.latency_qos = th->policy.throughput_qos = 0;
  th->policy.rt_priority = ThreadPolicy::kDefaultRtPriority;
  memset(th->policy.overrides, 0, sizeof th->policy.overrides);
  if (apply_nice) apply_nice_locked(th);
}

int validate_thread_policy(uint32_t flavor, const uint32_t* info, uint32_t count,
                           uint32_t* rt_comp_out, uint32_t* rt_cons_out, uint32_t* rt_prio_out) {
  // Flavors from XNU osfmk/mach/thread_policy.h & thread_policy_private.h.
  // Release XNU rejects THREAD_QOS_POLICY (flavor 9) on set with KERN_INVALID_ARGUMENT.
  *rt_comp_out = *rt_cons_out = 0;
  *rt_prio_out = ThreadPolicy::kDefaultRtPriority;
  switch (flavor) {
    case 1:  // THREAD_STANDARD_POLICY (count 0) / THREAD_EXTENDED_POLICY (count 1)
      return (count > 0 && !info) ? kKernInvalidArgument : kKernSuccess;
    case 2: case 10: {  // THREAD_TIME_CONSTRAINT(_WITH_PRIORITY)_POLICY
      if (!info || count < (flavor == 2 ? 4u : 5u)) return kKernInvalidArgument;
      if (flavor == 10 && info[4] != ThreadPolicy::kDefaultRtPriority) return kKernInvalidArgument;
      uint32_t comp = info[1], cons = info[2];
      if (cons < comp || comp < kMinRtQuantum || comp > kMaxRtQuantum) return kKernInvalidArgument;
      if (comp < cons / 2) comp = cons / 2 > kMaxRtQuantum ? kMaxRtQuantum : cons / 2;
      *rt_comp_out = comp;
      *rt_cons_out = cons;
      return kKernSuccess;
    }
    case 4:  // THREAD_AFFINITY_POLICY: unsupported on arm64 XNU
      return kKernNotSupported;
    case 3: case 5:  // THREAD_PRECEDENCE_POLICY, THREAD_BACKGROUND_POLICY
      return (!info || count < 1) ? kKernInvalidArgument : kKernSuccess;
    case 7:  // THREAD_LATENCY_QOS_POLICY
      if (!info || count < 1) return kKernInvalidArgument;
      if (info[0] != 0 && (info[0] < kLatencyQosTierMin || info[0] > kLatencyQosTierMax))
        return kKernInvalidArgument;
      return kKernSuccess;
    case 8:  // THREAD_THROUGHPUT_QOS_POLICY
      if (!info || count < 1) return kKernInvalidArgument;
      if (info[0] != 0 && (info[0] < kThroughputQosTierMin || info[0] > kThroughputQosTierMax))
        return kKernInvalidArgument;
      return kKernSuccess;
    default:
      return kKernInvalidArgument;
  }
}

void fill_default_policy(uint32_t flavor, uint32_t* info, uint32_t out_cnt) {
  switch (flavor) {
    case 1:
      if (out_cnt) info[0] = 1u;
      break;
    case 2: case 10:
      info[0] = 0; info[1] = 120000; info[2] = 240000; info[3] = 1;
      if (flavor == 10) info[4] = ThreadPolicy::kDefaultRtPriority;
      break;
    case 3: case 5: case 7: case 8:
      info[0] = 0;
      break;
    case 9:
      info[0] = 0; info[1] = 0;
      break;
  }
}
}  // namespace

uint8_t decode_pthread_priority_qos(uint64_t pp) { return decode_qos_mask(pp, 8); }

int32_t decode_pthread_priority_relpri(uint64_t pp) {
  if (pp & (kPrioSchedPriFlag | kPrioEventManagerFlag)) return 0;
  const uint8_t raw = static_cast<uint8_t>(pp & 0xffu);
  if (!raw) return 0;
  const int32_t rel = static_cast<int32_t>(static_cast<int8_t>(raw)) + 1;
  if (rel > 0) return 0;
  return rel < -15 ? -15 : rel;
}

uint32_t encode_pthread_priority_qos(uint8_t qos, int32_t relpri) {
  if (qos < 1 || qos > 6) return 0u;
  if (relpri > 0) relpri = 0;
  if (relpri < -15) relpri = -15;
  return (1u << (8u + qos - 1u)) | static_cast<uint32_t>(static_cast<uint8_t>(relpri - 1));
}

uint32_t workq_upcall_flags(uint64_t pp) {
  const uint8_t decoded = decode_pthread_priority_qos(pp);
  const uint32_t qos = decoded ? decoded : 4u;  // default
  uint32_t f = 0x00040000 /*NEWSPI*/ | 0x00004000 /*PRIO_QOS*/ | qos;
  if (pp & 0x80000000ull) f |= 0x00010000;  // OVERCOMMIT
  // The cooperative pool (Swift concurrency): the worker must come up marked as such,
  // or libdispatch drains the ordinary root queue of that QoS and the tasks never run.
  if (pp & kPrioCooperativeFlag) f |= 0x01000000;  // _PTHREAD_PRIORITY_COOPERATIVE_FLAG -> WQ_FLAG_THREAD_COOPERATIVE
  return f;
}

int effective_nice_delta(const ThreadPolicy& p, bool proc_bg_clamp) {
  // Process and thread DARWIN_BG always clamp to +6; QoS overrides only apply while the
  // thread has a requested QoS (XNU osfmk/kern/thread_policy.c), and stay within [0, +6].
  if (proc_bg_clamp || p.thread_bg_int || p.thread_bg_ext) return kNiceBackground;
  if (p.base_qos == 0) return 0;
  uint8_t eff = p.base_qos;
  if (p.dispatch_override_qos > eff) eff = p.dispatch_override_qos;
  for (const auto& e : p.overrides)
    if (e.count > 0 && e.qos > eff) eff = e.qos;
  for (const auto* n = p.override_overflow; n; n = n->next)
    if (n->entry.count > 0 && n->entry.qos > eff) eff = n->entry.qos;
  return (eff == 1 || eff == 2) ? kNiceBackground : eff == 3 ? kNiceUtility : 0;
}

void qos_nice_init() {
  errno = 0;
  const int base = getpriority(PRIO_PROCESS, 0);
  if (base == -1 && errno) return;
  // Going back up to the base takes RLIMIT_NICE (Android's init gives every process 40).
  struct rlimit rl = {};
  if (getrlimit(RLIMIT_NICE, &rl) != 0) return;
  const bool back = rl.rlim_cur == RLIM_INFINITY || 20 - static_cast<long>(rl.rlim_cur) <= base;
  g_base_nice = base;
  g_nice_usable = g_qos_nice && back;
  if (g_qos_nice && !back)
    logf("ikernel: QoS niceness off: RLIMIT_NICE %ld would not let a thread back to nice %d",
         static_cast<long>(rl.rlim_cur), base);
}

void qos_nice_apply(uint32_t qos, int32_t relpri) {
  if (ThreadHost* th = current_guest_thread()) {
    PolicyLock h(th->policy);
    th->policy.base_qos = qos <= 6 ? static_cast<uint8_t>(qos) : 0;
    th->policy.qos_relpri = qos ? (relpri > 0 ? 0 : relpri < -15 ? -15 : relpri) : 0;
    apply_nice_locked(th);
  }
}

int qos_nice_set_thread_bg(bool background) {
  ThreadHost* th = current_guest_thread();
  if (!th) return 0;
  PolicyLock h(th->policy);
  // XNU bsd/kern/kern_resource.c do_background_thread: unsupported on static workq threads;
  // otherwise strips requested QoS and returns -2 (translated from EIDRM) when QoS was removed.
  if (th->policy.workq_worker) return darwin::EPERM_;
  const bool had_qos = th->policy.base_qos != 0;
  if (had_qos) {
    th->policy.base_qos = 0;
    th->policy.qos_relpri = 0;
  }
  th->policy.thread_bg_int = background ? 1 : 0;
  apply_nice_locked(th);
  return had_qos ? -2 : 0;
}

bool qos_nice_is_background() {
  ThreadHost* th = current_guest_thread();
  if (!th) return false;
  PolicyLock h(th->policy);
  return th->policy.thread_bg_int != 0;
}

int qos_nice_on_thread_disk_iopol(int32_t policy) {
  // XNU bsd/kern/kern_resource.c iopolicysys_disk: DEFAULT (0) and PASSIVE (2) keep QoS;
  // IMPORTANT (1), THROTTLE (3), UTILITY (4), STANDARD (5) strip QoS (returning -2) on
  // non-static threads and return EINVAL on static workqueue threads with QoS.
  if (policy == 0 /*IOPOL_DEFAULT*/ || policy == 2 /*IOPOL_PASSIVE*/) return 0;
  ThreadHost* th = current_guest_thread();
  if (!th) return 0;
  PolicyLock h(th->policy);
  if (th->policy.base_qos == 0) return 0;
  if (th->policy.workq_worker) return darwin::EINVAL_;
  th->policy.base_qos = 0;
  th->policy.qos_relpri = 0;
  apply_nice_locked(th);
  return -2;
}

uint8_t qos_nice_register_main() {
  ThreadHost* th = current_guest_thread();
  if (!th) return 4;  // THREAD_QOS_LEGACY
  PolicyLock h(th->policy);
  if (th->policy.base_qos == 0 && !th->policy.workq_worker) {
    uint8_t q = proc::primordial_main_qos();
    if (!q) q = 4;  // THREAD_QOS_LEGACY (libpthread kern/kern_support.c)
    th->policy.base_qos = q;
    th->policy.qos_relpri = 0;
    apply_nice_locked(th);
  }
  return th->policy.base_qos ? th->policy.base_qos : 4;
}

void qos_nice_refresh() {
  if (ThreadHost* th = current_guest_thread()) { PolicyLock h(th->policy); apply_nice_locked(th); }
}

void qos_nice_refresh_process() {
  if (!g_nice_usable) return;
  do {
    thread_for_each_live(
        [](ThreadHost* th, void*) {
          PolicyLock h(th->policy, /*drain_deferred=*/false);
          apply_nice_locked(th);
        },
        nullptr);
  } while (qos_refresh_take_deferred());
}

void qos_nice_refresh_process_from_signal() {
  if (!g_nice_usable) return;
  int32_t self_tid = self_host_tid();
  thread_for_each_live_try(
      [](ThreadHost* th, void* p) {
        const int32_t tid = *static_cast<const int32_t*>(p);
        // Never spin in a signal handler (a sibling holding policy.lock may wait on a
        // heap lock held by this interrupted thread); defer with a seq_cst re-check.
        int32_t zero = 0;
        if (!th->policy.lock.compare_exchange_strong(zero, tid, std::memory_order_acquire,
                                                     std::memory_order_relaxed)) {
          qos_refresh_mark_deferred();
          zero = 0;
          if (!th->policy.lock.compare_exchange_strong(zero, tid, std::memory_order_seq_cst,
                                                       std::memory_order_relaxed))
            return;
        }
        apply_nice_locked(th);
        th->policy.lock.store(0, std::memory_order_seq_cst);
      },
      &self_tid);
}

void qos_nice_on_exec() {
  if (ThreadHost* th = current_guest_thread()) {
    PolicyLock h(th->policy);
    th->policy.reset_fields();
    th->policy.base_qos = proc::primordial_main_qos();
    apply_nice_locked(th);
  }
}

void qos_nice_on_exit() {
  if (ThreadHost* th = current_guest_thread()) {
    PolicyLock h(th->policy);
    th->policy.reset_fields();
    th->policy.dead = 1;
  }
}

void qos_nice_worker_reset(uint32_t qos, bool manager) {
  reset_worker_policy(current_guest_thread(), qos, /*apply_nice=*/true, manager);
}

trap::Sys bsdthread_ctl(const uint64_t* a) {
  namespace d = darwin;
  auto resolve_key = [](uint64_t port, uint32_t* kp_out, uint64_t* key_out) -> bool {
    const uint32_t kp = static_cast<uint32_t>(port);
    if (!kp) return false;
    const uint64_t key = ipc::kobject_key(kp, mig::Kobj::kThread);
    if (!key) return false;
    *kp_out = kp;
    *key_out = key;
    return true;
  };
  // Commands from XNU bsd/pthread/bsdthread_private.h (BSDTHREAD_CTL_*).
  switch (a[0]) {
    case 0x010:  // BSDTHREAD_CTL_SET_QOS (retired in XNU)
    case 0x401:  // BSDTHREAD_CTL_QOS_DISPATCH_ASYNCHRONOUS_OVERRIDE_ADD (retired in XNU)
    case 0x402:  // BSDTHREAD_CTL_QOS_DISPATCH_ASYNCHRONOUS_OVERRIDE_RESET (retired in XNU)
      return trap::Sys::fail(d::ENOTSUP_);
    case 0x020:  // BSDTHREAD_CTL_GET_QOS (removed from XNU switch)
      return trap::Sys::fail(d::EINVAL_);
    case 0x040: {  // BSDTHREAD_CTL_QOS_OVERRIDE_START(kport, priority, resource)
      const uint8_t qos = decode_pthread_priority_qos(a[2]);
      if (!qos) return trap::Sys::fail(d::EINVAL_);
      uint32_t kp = 0; uint64_t key = 0;
      if (!resolve_key(a[1], &kp, &key)) return trap::Sys::fail(d::ESRCH_);
      struct Ctx { uint64_t res; uint8_t qos; } ctx{a[3], qos};
      const bool ok = thread_with_port(
          kp, key,
          [](ThreadHost* th, void* p) {
            auto* c = static_cast<Ctx*>(p);
            PolicyLock h(th->policy);
            override_add_locked(th->policy, c->res, c->qos);
            apply_nice_locked(th);
          },
          &ctx);
      return ok ? trap::Sys::ok() : trap::Sys::fail(d::ESRCH_);
    }
    case 0x080: {  // BSDTHREAD_CTL_QOS_OVERRIDE_END(kport, resource, 0)
      if (a[3] != 0) return trap::Sys::fail(d::EINVAL_);
      uint32_t kp = 0; uint64_t key = 0;
      if (!resolve_key(a[1], &kp, &key)) return trap::Sys::fail(d::ESRCH_);
      uint64_t res = a[2];
      const bool ok = thread_with_port(
          kp, key,
          [](ThreadHost* th, void* p) {
            PolicyLock h(th->policy);
            override_end_locked(th->policy, *static_cast<uint64_t*>(p));
            apply_nice_locked(th);
          },
          &res);
      return ok ? trap::Sys::ok() : trap::Sys::fail(d::ESRCH_);
    }
    case 0x100: {  // BSDTHREAD_CTL_SET_SELF(priority, voucher, flags)
      // Flags from XNU bsd/pthread/workqueue_internal.h (WORKQ_SET_SELF_*).
      const uint64_t pp = a[1], flags = a[3];
      if (!flags) return trap::Sys::ok();
      if ((flags & 0x4ull /*FIXEDPRIORITY*/) && (flags & 0x8ull /*TIMESHARE*/))
        return trap::Sys::fail(d::EINVAL_);
      const bool want_qos = (flags & (0x1ull /*QOS*/ | 0x40ull /*QOS_OVERRIDE*/)) != 0;
      const bool want_ovr = (flags & 0x40ull /*QOS_OVERRIDE*/) != 0;
      uint8_t new_qos = 0, new_ovr = 0;
      int32_t new_relpri = 0;
      if (want_qos) {
        if (!decode_priority_to_qos(pp, &new_qos, &new_relpri))
          return trap::Sys::fail(d::EINVAL_);
        if (want_ovr) {
          new_ovr = decode_qos_mask(pp, 14);
          if (!(pp & kPrioCooperativeFlag) || !(pp & kPrioOverrideQosFlag) || !new_ovr)
            return trap::Sys::fail(d::EINVAL_);
        } else if (pp & kPrioOverrideQosFlag) {
          return trap::Sys::fail(d::EINVAL_);
        }
      }
      ThreadHost* th = current_guest_thread();
      if (!th) return trap::Sys::ok();
      PolicyLock h(th->policy);
      if (want_qos) {
        // XNU bsd/pthread/pthread_workqueue.c bsdthread_set_self:
        // non-workqueue threads without requested QoS get EPERM; manager workers get EINVAL.
        if (!th->policy.workq_worker) {
          if (th->policy.base_qos == 0) return trap::Sys::fail(d::EPERM_);
        } else if (th->policy.workq_manager) {
          return trap::Sys::fail(d::EINVAL_);
        }
        th->policy.base_qos = new_qos;
        th->policy.qos_relpri = new_relpri;
        // Cooperative override updates are monotonic so they never clobber a concurrent 0x400 override.
        if (th->policy.workq_worker && want_ovr && new_ovr > th->policy.dispatch_override_qos)
          th->policy.dispatch_override_qos = new_ovr;
      }
      if (flags & (0x8ull /*TIMESHARE*/ | 0x4ull /*FIXEDPRIORITY*/)) {
        if (th->policy.workq_worker) {
          apply_nice_locked(th);
          return trap::Sys::fail(d::ENOTSUP_);
        }
        th->policy.rt_policy = 0;
        th->policy.timeshare = (flags & 0x8ull) ? 1 : 0;
      }
      apply_nice_locked(th);
      return trap::Sys::ok();
    }
    case 0x200: {  // BSDTHREAD_CTL_QOS_OVERRIDE_RESET(0, 0, 0)
      if (ThreadHost* th = current_guest_thread()) {
        PolicyLock h(th->policy);
        if (!th->policy.workq_worker) return trap::Sys::fail(d::EPERM_);
        th->policy.dispatch_override_qos = 0;
        apply_nice_locked(th);
      }
      return trap::Sys::ok();
    }
    case 0x400: {  // BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH(kport, priority, ulock_addr)
      const uint8_t qos = decode_pthread_priority_qos(a[2]);
      if (!qos) return trap::Sys::fail(d::EINVAL_);
      uint32_t kp = 0; uint64_t key = 0;
      if (!resolve_key(a[1], &kp, &key)) return trap::Sys::fail(d::ESRCH_);
      struct Ctx { uint64_t ulock_addr; uint32_t kp; uint8_t qos; int err; } ctx{a[3], kp, qos, 0};
      const bool ok = thread_with_port(
          kp, key,
          [](ThreadHost* th, void* p) {
            auto* c = static_cast<Ctx*>(p);
            PolicyLock h(th->policy);
            if (!th->policy.workq_worker) {
              c->err = d::EPERM_;
              return;
            }
            // Match XNU bsd/pthread/pthread_workqueue.c workq_thread_add_dispatch_override:
            // under the thread lock, verify *ulock_addr still names kport (low 2 bits are
            // lock flags; Mach port names always have low 2 bits = 0x3, bsd/sys/ulock.h).
            if (c->ulock_addr) {
              uint32_t owner_word = 0;
              if (trap::copy_in(&owner_word, c->ulock_addr, sizeof owner_word) &&
                  (owner_word | 0x3u) != c->kp) {
                return;
              }
            }
            if (c->qos > th->policy.dispatch_override_qos) th->policy.dispatch_override_qos = c->qos;
            apply_nice_locked(th);
          },
          &ctx);
      if (!ok) return trap::Sys::fail(d::ESRCH_);
      return ctx.err ? trap::Sys::fail(ctx.err) : trap::Sys::ok();
    }
    default:
      return trap::Sys::ok();
  }
}

int thread_policy_set(uint32_t thread_port, uint64_t thread_key, bool known_kthread, uint32_t flavor,
                      const uint32_t* info, uint32_t count) {
  if (!thread_port) return kKernInvalidArgument;
  struct Ctx {
    uint32_t flavor, count;
    const uint32_t* info;
    int kr;
  } ctx{flavor, count, info, kKernSuccess};
  const bool found = thread_with_port(
      thread_port, thread_key,
      [](ThreadHost* th, void* p) {
        auto* c = static_cast<Ctx*>(p);
        PolicyLock h(th->policy);
        // XNU osfmk/kern/thread_policy.c rejects policy changes on static workq threads
        // before flavor validation or QoS stripping.
        if (th->policy.workq_worker) {
          c->kr = kKernPolicyStatic;
          return;
        }
        uint32_t rt_comp = 0, rt_cons = 0, rt_prio = ThreadPolicy::kDefaultRtPriority;
        const int v = validate_thread_policy(c->flavor, c->info, c->count, &rt_comp, &rt_cons, &rt_prio);
        if (v != kKernSuccess) {
          c->kr = v;
          return;
        }
        // XNU strips thread QoS when another Mach thread policy is applied successfully.
        th->policy.base_qos = 0;
        th->policy.qos_relpri = 0;
        switch (c->flavor) {
          case 1:
            th->policy.rt_policy = 0;
            th->policy.timeshare = (c->count == 0 || c->info[0] != 0) ? 1 : 0;
            break;
          case 2: case 10:
            th->policy.rt_period = c->info[0];
            th->policy.rt_computation = rt_comp;
            th->policy.rt_constraint = rt_cons;
            th->policy.rt_preemptible = c->info[3];
            th->policy.rt_priority = rt_prio;
            th->policy.rt_policy = 1;
            th->policy.timeshare = 0;
            break;
          case 3: th->policy.importance = static_cast<int32_t>(c->info[0]); break;
          case 5: {
            const uint8_t on = c->info[0] == 0x1000u ? 1 : 0;
            if (th == current_guest_thread()) th->policy.thread_bg_int = on;
            else th->policy.thread_bg_ext = on;
            break;
          }
          case 7: th->policy.latency_qos = c->info[0]; break;
          case 8: th->policy.throughput_qos = c->info[0]; break;
        }
        apply_nice_locked(th);
        c->kr = kKernSuccess;
      },
      &ctx);
  if (found) return ctx.kr;
  // Valid remote-task kThread port (kobject_key == 0 for foreign owner): validate first,
  // then deny cross-task THREAD_BACKGROUND_POLICY (KERN_PROTECTION_FAILURE = 2).
  if (known_kthread && thread_key == 0) {
    uint32_t rt_comp = 0, rt_cons = 0, rt_prio = ThreadPolicy::kDefaultRtPriority;
    const int v = validate_thread_policy(flavor, info, count, &rt_comp, &rt_cons, &rt_prio);
    if (v != kKernSuccess) return v;
    return flavor == 5 ? kKernProtectionFailure : kKernSuccess;
  }
  return kKernInvalidArgument;
}

int thread_policy_get(uint32_t thread_port, uint64_t thread_key, bool known_kthread, uint32_t flavor,
                      uint32_t* info, uint32_t* count, uint32_t* is_default) {
  if (!thread_port || !info || !count || !is_default) return 4;
  if (flavor == 4) {  // THREAD_AFFINITY_POLICY: unsupported on arm64 XNU
    const bool live = thread_with_port(thread_port, thread_key, [](ThreadHost*, void*) {}, nullptr);
    if (live || (known_kthread && thread_key == 0)) return 46;  // KERN_NOT_SUPPORTED
    return 4;
  }
  uint32_t need = (flavor == 2) ? 4u : (flavor == 10) ? 5u : (flavor == 9) ? 2u
                : (flavor == 1 || flavor == 3 || flavor == 5 || flavor == 7 || flavor == 8) ? 1u : 0u;
  if (!need || (*count < need && flavor != 1)) return 4;
  const uint32_t out_cnt = *count < need ? *count : need;
  const bool req_def = *is_default != 0;
  struct Ctx {
    uint32_t flavor, out_cnt, def;
    bool req_def;
    uint32_t* info;
  } ctx{flavor, out_cnt, req_def ? 1u : 0u, req_def, info};
  const bool found = thread_with_port(
      thread_port, thread_key,
      [](ThreadHost* th, void* p) {
        auto* c = static_cast<Ctx*>(p);
        PolicyLock h(th->policy);
        if (c->req_def) {
          fill_default_policy(c->flavor, c->info, c->out_cnt);
          c->def = 1;
          return;
        }
        switch (c->flavor) {
          case 1:
            if (c->out_cnt) c->info[0] = th->policy.rt_policy ? 1u : (th->policy.timeshare ? 1u : 0u);
            c->def = th->policy.rt_policy ? 1u : 0u;
            break;
          case 2: case 10:
            if (th->policy.rt_policy) {
              c->info[0] = th->policy.rt_period;
              c->info[1] = th->policy.rt_computation;
              c->info[2] = th->policy.rt_constraint;
              c->info[3] = th->policy.rt_preemptible;
              if (c->flavor == 10) c->info[4] = th->policy.rt_priority;
              c->def = 0;
            } else {
              fill_default_policy(c->flavor, c->info, c->out_cnt);
              c->def = 1;
            }
            break;
          case 3: c->info[0] = static_cast<uint32_t>(th->policy.importance); break;
          case 5: {
            const uint8_t bg = (th == current_guest_thread()) ? th->policy.thread_bg_int
                                                              : th->policy.thread_bg_ext;
            c->info[0] = bg ? 0x1000u : 0u;
            break;
          }
          case 7: c->info[0] = th->policy.latency_qos; break;
          case 8: c->info[0] = th->policy.throughput_qos; break;
          case 9:
            c->info[0] = th->policy.base_qos;
            c->info[1] = static_cast<uint32_t>(th->policy.qos_relpri);
            break;
        }
      },
      &ctx);
  if (!found) {
    if (!(known_kthread && thread_key == 0)) return 4;
    fill_default_policy(flavor, info, out_cnt);
    *count = out_cnt;
    *is_default = (req_def || flavor == 2 || flavor == 10) ? 1u : 0u;
    return 0;
  }
  *count = out_cnt;
  *is_default = ctx.def;
  return 0;
}

namespace {

long futex(void* addr, int op, int val, const struct timespec* ts = nullptr) {
  return futex_call(addr, op, val, ts);
}

struct Worker;
thread_local Worker* t_worker = nullptr;
struct Start {
  GuestRegs regs;
  uint32_t port;
  uint64_t port_key = 0;
  uint32_t kevent_flags = 0;  // workqueue start: registers are built on the new thread
  Worker* worker = nullptr;
  uint32_t sigmask = 0;       // creator's Darwin signal mask (0 for workqueue threads)
  sem_t* ready = nullptr;     // only bsdthread_create waits for a live thread port
  bool suspended = false;     // PTHREAD_START_SUSPENDED: held until thread_resume
  uint8_t initial_qos = 0;    // XNU THREAD_QOS_* from bsdthread_create flags
  int32_t initial_relpri = 0;
};
void park_until_request(Worker* w);
bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r);
void sync_worker_port(ThreadHost* th, Worker* w);

void* host_thread_main(void* arg) {
  Start s = *static_cast<Start*>(arg);
  delete static_cast<Start*>(arg);
  ThreadHost* th = thread_prepare();
  guest_signals_set_mask(th, s.sigmask);
  __atomic_store_n(&th->thread_port_key, s.port_key, __ATOMIC_RELEASE);
  __atomic_store_n(&th->thread_port, s.port, __ATOMIC_RELEASE);
  ILOG(kTrap, "  thread port %#x is host tid %d", s.port, th->host_tid);
  // A thread made by a background worker has its niceness: a plain thread starts at its
  // requested QoS or the process's own (a worker's is set as it takes its work).
  if (!s.worker) qos_nice_apply(s.initial_qos, s.initial_relpri);
  if (s.worker) {
    t_worker = s.worker;
    {
      PolicyLock h(th->policy);
      th->policy.workq_worker = 1;
    }
    // A new workqueue thread: build its upcall here, where waiting is allowed.
    bool first = true;
    while (!wq_start_regs(s.worker, s.kevent_flags, &s.regs)) {
      park_until_request(s.worker);
      sync_worker_port(th, s.worker);
      first = false;
      s.kevent_flags = 0;
    }
    (void)first;
  }
  th->tsd = s.regs.x18;
  // XNU writes the thread's port into its TSD slot along with the TSD base.
  *reinterpret_cast<uint32_t*>(s.regs.x18 + g_reg.mach_thread_self_offset) = th->thread_port;
  // pthread_create_suspended_np: the creator sets the thread up and thread_resume's it. The
  // count is up before the creator learns of the thread, so its thread_resume finds it. A thread
  // the live table has no room for cannot be found, so it could never be resumed: it starts at
  // once (as every thread did before), rather than wait for ever.
  const bool hold = s.suspended && thread_registered(th);
  if (hold) __atomic_store_n(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
  if (s.ready) sem_post(s.ready);
  for (int32_t c; hold && (c = __atomic_load_n(&th->suspend_count, __ATOMIC_SEQ_CST)) > 0;)
    futex(&th->suspend_count, FUTEX_WAIT_PRIVATE, c);
  idroid_enter_guest_regs(&s.regs.x[0]);
}

// ---- workqueue ------------------------------------------------------------------

constexpr uint64_t kWqStackSize = 512 * 1024;
constexpr uint64_t kPthreadTOffset = 12 * 1024;

struct Request {
  uint32_t upcall_flags;  // priority and overcommit bits; KEVENT for event delivery
  uint64_t wl_id = 0;     // WORKLOOP: the workloop to serve
};
constexpr uint32_t kFlagWorkloop = 0x00400000;  // WQ_FLAG_THREAD_WORKLOOP
constexpr uint32_t kFlagKevent = 0x00080000;
constexpr uint32_t kFlagManager = 0x00100000;  // WQ_FLAG_THREAD_EVENT_MANAGER
constexpr uint64_t kKeventListLen = 16, kKevSize = 72, kKeventDataSize = 32 * 1024;
std::atomic<bool> g_kevent_requested[2];  // [0] normal, [1] manager
std::atomic<bool> g_manager_busy{false};  // one event manager thread at a time

struct Worker {
  uint64_t stack_base;  // guard page at stack_base
  uint32_t port;
  uint64_t port_key = 0;
  std::atomic<int> wake{0};
  Request req{};
  Worker* next_idle = nullptr;
  uint64_t serving_wl = 0;
  bool constrained = false;  // counted in g_constrained while it runs its request
};

Lock g_wq_lock;
Worker* g_idle = nullptr;
constexpr int kMaxWorkers = 4096;
int g_nworkers = 0;

// XNU's admission: constrained requests (neither overcommit nor event delivery) run on
// at most wq_max_constrained_threads (WORKQUEUE_MAXTHREADS / 8) threads, blocked ones
// included; the rest wait until one of those threads returns. Without the bound a work
// item that keeps re-queueing itself while others block starts a thread each time.
constexpr int kMaxConstrained = 64;
constexpr int kMaxThreads = 512;  // WORKQUEUE_MAXTHREADS
int g_constrained = 0;
constexpr int kMaxPending = 1024;
Request g_pending[kMaxPending];
int g_npending = 0;

bool is_constrained(const Request& rq) {
  return !(rq.upcall_flags & (0x00010000 /*OVERCOMMIT*/ | kFlagKevent | kFlagWorkloop | kFlagManager));
}

uint32_t upcall_from_priority(uint64_t pp) { return workq_upcall_flags(pp); }

// Registers for entering _pthread_wqthread on a worker's stack. For a KEVENT upcall the
// events go below the pthread_t, their message data below them (xnu's layout), and
// `changes` (from THREAD_KEVENT_RETURN) are applied first. Returns false when a KEVENT
// upcall finds nothing to deliver.
bool wq_regs(const Worker& w, uint32_t flags, bool reuse, GuestRegs* out, uint64_t changes = 0,
             int nchanges = 0) {
  uint64_t self = w.stack_base + kWqStackSize + vm::kPage + kPthreadTOffset;
  GuestRegs r{};
  r.pc = g_reg.wqthread;
  r.x[0] = self;
  r.x[1] = w.port;
  r.x[2] = w.stack_base + vm::kPage;  // stack bottom (above the guard)
  r.x[3] = 0;
  r.x[5] = 0;
  r.sp = self & ~15ull;
  if (flags & kFlagWorkloop) {
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize - 16;
    uint64_t left = 0;
    uint64_t id = w.serving_wl ? w.serving_wl : w.req.wl_id;
    int n = kevent::workloop_collect(id, changes, nchanges, list, data, kKeventDataSize, &left,
                                     reuse && w.serving_wl == id, w.port);
    if (n <= 0) {
      const_cast<Worker&>(w).serving_wl = 0;
      return false;
    }
    const_cast<Worker&>(w).serving_wl = id;
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (flags & kFlagKevent) {
    bool manager = flags & kFlagManager;
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize;
    uint64_t left = 0;
    int n;
    if (manager) {
      // The event manager is exclusive: the thread that holds it (serving_wl == ~0)
      // keeps it until a collection finds nothing; others deliver nothing.
      if (w.serving_wl != ~0ull) {
        bool expected = false;
        if (!g_manager_busy.compare_exchange_strong(expected, true)) {
          // The busy manager rescans when it finishes; this request is spent (left set,
          // it would swallow every later manager request).
          g_kevent_requested[1].store(false);
          return false;
        }
      }
      const_cast<Worker&>(w).serving_wl = ~0ull;  // marks the manager thread
      g_kevent_requested[1].store(false);
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, true);
      if (n <= 0) {
        const_cast<Worker&>(w).serving_wl = 0;
        g_manager_busy.store(false);
        if (kevent::workq_pending(true)) kevent_request(true);
        return false;
      }
    } else {
      g_kevent_requested[0].store(false);
      bool pending;
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, false, &pending);
      if (pending) kevent_request(false);
      if (n <= 0) return false;
    }
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (nchanges) {
    kevent::workq_apply(changes, nchanges);
  }
  r.x[4] = flags | 0x00200000 /*TSD_BASE_SET*/ | (reuse ? 0x00020000 /*REUSE*/ : 0);
  r.x18 = self + g_reg.tsd_offset;
  *out = r;
  // (On the worker's own thread: its start, or its return for more work.) Clear any
  // transient override or BG state from the previous work item and apply the new QoS.
  reset_worker_policy(current_guest_thread(),
                      (flags & 0x00004000 /*PRIO_QOS*/) ? (flags & 0xfff) : 0,
                      /*apply_nice=*/true,
                      /*manager=*/(flags & kFlagManager) != 0);
  return true;
}

Worker* new_worker() {
  uint64_t size = kWqStackSize + vm::kPage + kPthreadTOffset + g_reg.pthread_size;
  uint64_t base = 0x170000000ull;
  if (g_nworkers >= kMaxWorkers) return nullptr;
  if (vm::map_anon(&base, size, 0, 1 /*ANYWHERE*/, 3) != 0) return nullptr;
  vm::protect(base, vm::kPage, 0);  // guard
  auto* w = new Worker;
  w->stack_base = base;
  w->port = ipc::kobject_port(mig::Kobj::kThread, 0);
  w->port_key = ipc::kobject_key(w->port, mig::Kobj::kThread);
  ++g_nworkers;
  return w;
}

// Called with g_wq_lock held: hands the request to an idle worker or starts one.
void start_worker(const Request& rq) {
  bool constrained = is_constrained(rq);
  if (constrained && g_constrained >= kMaxConstrained) {
    if (g_npending < kMaxPending) g_pending[g_npending++] = rq;
    else logf("ikernel: workqueue: constrained request dropped (queue full)");
    return;
  }
  if (!g_idle && g_nworkers - (g_idle ? 1 : 0) >= kMaxThreads) {
    if (g_npending < kMaxPending) g_pending[g_npending++] = rq;
    return;
  }
  if (constrained) ++g_constrained;
  if (Worker* w = g_idle) {
    g_idle = w->next_idle;
    w->constrained = constrained;
    w->req = rq;
    w->wake.store(1, std::memory_order_release);
    futex(&w->wake, FUTEX_WAKE_PRIVATE, 1);
    return;
  }
  Worker* w = new_worker();
  if (!w) {
    if (constrained) --g_constrained;
    logf("ikernel: workqueue: no worker available");
    return;
  }
  const uint32_t init_port = w->port;
  auto* s = new Start{{}, init_port, w->port_key};
  s->kevent_flags = rq.upcall_flags;
  s->worker = w;
  w->constrained = constrained;
  w->req = rq;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  pthread_t t;
  if (create_host_thread(&t, &attr, host_thread_main, s) != 0) logf("ikernel: workqueue: thread failed");
  pthread_attr_destroy(&attr);
  ILOG(kTrap, "  workq: new worker port %#x flags %#x", init_port, rq.upcall_flags);
}

// Ensures a workqueue worker still carries a live send right to its thread kobject and keeps
// w->port (and any active workloop servicer/owner record) synchronized with th->thread_port
// if the guest dropped its send right or M_thread_self_trap restored a new port name.
void sync_worker_port(ThreadHost* th, Worker* w) {
  uint32_t old_port = w->port;
  uint32_t cur = th->thread_port;
  uint64_t cur_key = cur ? ipc::kobject_key(cur, mig::Kobj::kThread) : 0;
  if (!w->port_key || cur_key != w->port_key) {
    cur = ipc::kobject_copyout_send(w->port_key, mig::Kobj::kThread);
    if (!cur) {
      if (cur_key && cur_key == th->thread_port_key) {
        cur = th->thread_port;
        w->port_key = cur_key;
      } else {
        cur = ipc::kobject_port(mig::Kobj::kThread, 0);
        w->port_key = ipc::kobject_key(cur, mig::Kobj::kThread);
      }
    }
    __atomic_store_n(&th->thread_port_key, w->port_key, __ATOMIC_RELEASE);
    __atomic_store_n(&th->thread_port, cur, __ATOMIC_RELEASE);
  }
  if (old_port != cur) {
    if (w->serving_wl && w->serving_wl != ~0ull)
      kevent::workloop_rebind_thread(w->serving_wl, old_port, cur);
    w->port = cur;
  }
}

// Blocks until start_worker hands this worker a request (w->req).
void park_until_request(Worker* w) {
  {
    Hold h(g_wq_lock);
    if (w->constrained) {
      --g_constrained;
      w->constrained = false;
    }
    // A waiting request this thread may run: take it instead of parking.
    for (int i = 0; i < g_npending; ++i) {
      bool c = is_constrained(g_pending[i]);
      if (c && g_constrained >= kMaxConstrained) continue;
      w->req = g_pending[i];
      for (int k = i + 1; k < g_npending; ++k) g_pending[k - 1] = g_pending[k];
      --g_npending;
      if (c) ++g_constrained;
      w->constrained = c;
      return;
    }
    w->wake.store(0);
    w->next_idle = g_idle;
    g_idle = w;
  }
  while (w->wake.load(std::memory_order_acquire) == 0) futex(&w->wake, FUTEX_WAIT_PRIVATE, 0);
}

bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r) {
  if (!flags) flags = w->req.upcall_flags;
  return wq_regs(*w, flags, false, r);
}

void restart(trap::Ctx& c, const GuestRegs& r) {
  auto& m = c.uc->uc_mcontext;
  for (int i = 0; i < 31; ++i) m.regs[i] = 0;
  for (int i = 0; i < 8; ++i) m.regs[i] = r.x[i];
  m.regs[18] = r.x18;
  m.sp = r.sp;
  m.pc = r.pc;
  c.th->tsd = r.x18;
  *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = c.th->thread_port;
}

// WQOPS_THREAD_RETURN / THREAD_KEVENT_RETURN: apply returned changes, deliver more
// events at once if there are some, else park until a request arrives and restart
// _pthread_wqthread with REUSE by rewriting the saved context. Returns false when
// called from a non-workqueue thread (or a forked child whose worker table was reset).
bool park_worker(trap::Ctx& c, uint64_t changes, int nchanges, bool kevent_thread, bool workloop = false) {
  Worker* w = t_worker;
  if (!w || !c.th) return false;
  sync_worker_port(c.th, w);
  GuestRegs r;
  if (workloop) {
    // Same workloop again if it still has work (its changes applied first).
    if (wq_regs(*w, w->req.upcall_flags | kFlagWorkloop | kFlagKevent, true, &r, changes, nchanges)) {
      restart(c, r);
      return true;
    }
    w->serving_wl = 0;
    reset_worker_policy(c.th, 0, /*apply_nice=*/false);
    while (true) {
      park_until_request(w);
      sync_worker_port(c.th, w);
      if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
    }
    restart(c, r);
    return true;
  }
  if (kevent_thread && wq_regs(*w, w->req.upcall_flags | kFlagKevent, true, &r, changes, nchanges)) {
    // more events of the same kind: deliver at once
    restart(c, r);
    return true;
  }
  if (!kevent_thread && nchanges) {
    GuestRegs ignored;
    wq_regs(*w, 0, true, &ignored, changes, nchanges);
  } else {
    reset_worker_policy(c.th, 0, /*apply_nice=*/false);
  }
  while (true) {
    park_until_request(w);
    sync_worker_port(c.th, w);
    if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
  }
  restart(c, r);
  return true;
}

}  // namespace

void workloop_request(uint64_t id, int32_t qos) {
  // Called with the kevent lock held; one request per idle workloop (it is marked as
  // being served when a thread collects it).
  const uint8_t decoded = decode_pthread_priority_qos(static_cast<uint32_t>(qos));
  const uint32_t q = decoded ? decoded : 4u;
  ILOG(kTrap, "  workq: workloop %#llx request qos %u", (unsigned long long)id, q);
  Hold h(g_wq_lock);
  Request rq{0x00040000 | 0x00004000 | q | kFlagKevent | kFlagWorkloop, id};
  start_worker(rq);
}

void reset_after_fork() {
  t_worker = nullptr;
  // The child's one thread may be a background worker's copy: reset thread policy and
  // re-apply niceness from the child's inherited process BG state.
  if (ThreadHost* th = current_guest_thread()) {
    __atomic_store_n(&th->host_tid, static_cast<int32_t>(syscall(SYS_gettid)), __ATOMIC_RELEASE);
    th->policy.reset_unlocked();
    PolicyLock h(th->policy);
    apply_nice_locked(th);
  }
  new (&g_wq_lock) Lock();
  g_idle = nullptr;
  g_nworkers = 0;
  g_constrained = 0;
  g_npending = 0;
  g_kevent_requested[0].store(false);
  g_kevent_requested[1].store(false);
  g_manager_busy.store(false);  // The parent's event manager cannot collect for the child.
  threads_retired_reset();
}

void reset_on_exec() {
  t_worker = nullptr;
  {
    Hold h(g_wq_lock);
    g_idle = nullptr;
    g_nworkers = 0;
    g_constrained = 0;
    g_npending = 0;
    g_kevent_requested[0].store(false);
    g_kevent_requested[1].store(false);
    g_manager_busy.store(false);
  }
  threads_live_reset_on_exec();
}

void kill_others() {
  ILOG(kMissing, "execve: other threads of the old image are not stopped");
}

void kevent_request(bool manager) {
  if (manager && g_manager_busy.load()) return;  // the busy manager collects on return
  bool expected = false;
  if (!g_kevent_requested[manager].compare_exchange_strong(expected, true)) return;
  ILOG(kTrap, "  workq: kevent request%s", manager ? " (manager)" : "");
  Hold h(g_wq_lock);
  // The manager thread carries no QoS; a kevent thread runs at default QoS (4).
  start_worker(Request{manager ? (0x00040000 | kFlagKevent | kFlagManager)
                               : (0x00040000 | 0x00004000 | 4 | kFlagKevent)});
}

int spawn(const GuestRegs& r, uint32_t port, bool suspended, uint8_t initial_qos, int32_t initial_relpri) {
  sem_t ready;
  if (sem_init(&ready, 0, 0)) return errno;
  auto* s = new Start{r, port, ipc::kobject_key(port, mig::Kobj::kThread)};
  s->ready = &ready;
  s->suspended = suspended;
  s->initial_qos = initial_qos;
  s->initial_relpri = initial_relpri;
  if (ThreadHost* cur = current_thread()) s->sigmask = cur->guest_sigmask;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  pthread_t t;
  int err = create_host_thread(&t, &attr, host_thread_main, s);
  pthread_attr_destroy(&attr);
  if (err) {
    delete s;
  } else {
    // A decoder may query the port as soon as pthread_create returns. The host pthread
    // existing is not enough: thread_prepare must have registered it and the child must
    // have published both its port and the TSD slot pthread_join reads.
    while (sem_wait(&ready))
      if (errno != EINTR) fatal("waiting for guest thread");
  }
  sem_destroy(&ready);
  return err;
}

// bsdthread_create(func, func_arg, stack, pthread, flags)
trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a) {
  uint32_t flags = static_cast<uint32_t>(a[4]);
  if (!(flags & 0x01000000)) return trap::Sys::fail(darwin::EINVAL_);  // PTHREAD_START_CUSTOM
  uint8_t initial_qos = 0;
  int32_t initial_relpri = 0;
  if (!(flags & kPthreadStartSetSched) && (flags & kPthreadStartQosClass)) {
    if (!decode_priority_to_qos(flags & 0x00ffffffu, &initial_qos, &initial_relpri))
      return trap::Sys::fail(darwin::EINVAL_);
  }
  const bool suspended = flags & 0x20000000u;                          // PTHREAD_START_SUSPENDED
  flags &= ~0x20000000u;
  flags |= 0x10000000;                                                 // TSD_BASE_SET
  uint32_t port = ipc::kobject_port(mig::Kobj::kThread, 0);
  GuestRegs r{};
  r.pc = g_reg.thread_start;
  r.x[0] = a[3];  // pthread_t
  r.x[1] = port;
  r.x[2] = a[0];  // func
  r.x[3] = a[1];  // arg
  r.x[4] = a[2];  // stack
  r.x[5] = flags;
  r.sp = a[2];
  r.x18 = a[3] + g_reg.tsd_offset;
  ILOG(kTrap, "  bsdthread_create: port %#x pthread %#llx sig %#llx flags %#x", port,
       (unsigned long long)a[3], (unsigned long long)*reinterpret_cast<uint64_t*>(a[3]), flags);
  if (int err = spawn(r, port, suspended, initial_qos, initial_relpri)) {
    ipc::kobject_destroy(port);
    ipc::port_deallocate(port);
    return trap::Sys::fail(darwin::err(err));
  }
  return trap::Sys::ok(a[3]);
}

// bsdthread_terminate(stackaddr, size, kthport, sem)
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a) {
  if (a[0] && a[1]) vm::deallocate(a[0], a[1]);
  if (a[3]) ipc::semaphore_signal(static_cast<uint32_t>(a[3]), false);
  qos_nice_on_exit();
  // The thread is gone: so is its port, and the right libpthread kept for it (a[2]) is
  // released, as XNU does here.
  if (a[2]) {
    ipc::kobject_destroy(static_cast<uint32_t>(a[2]));
    ipc::port_deallocate(static_cast<uint32_t>(a[2]));
  }
  if (gettid() == getpid()) {
    // The main thread (dispatch_main): a host leader that exits turns the process into
    // a zombie in /proc while its threads run on. Park it instead.
    while (true) pause();
  }
  thread_retire();
  pthread_exit(nullptr);
}

// workq_kernreturn(options, item, affinity, prio)
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a) {
  uint32_t op = static_cast<uint32_t>(a[0]);
  switch (op) {
    case 0x020:  // WQOPS_QUEUE_REQTHREADS(n = a[2], priority = a[3])
    case 0x030: {
      int n = static_cast<int>(a[2]);
      Request rq{upcall_from_priority(a[3])};
      Hold h(g_wq_lock);
      for (int i = 0; i < n; ++i) start_worker(rq);
      return trap::Sys::ok();
    }
    case 0x004:  // WQOPS_THREAD_RETURN: park; never returns to the caller
      if (!park_worker(c, 0, 0, false)) return trap::Sys::fail(darwin::EINVAL_);
      return trap::Sys::ok(c.x()[0], c.x()[1]);  // keeps the new x0/x1
    case 0x100:  // WQOPS_THREAD_WORKLOOP_RETURN(eventlist, nevents)
      if (!park_worker(c, a[1], static_cast<int>(a[2]), false, true))
        return trap::Sys::fail(darwin::EINVAL_);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x040:  // WQOPS_THREAD_KEVENT_RETURN(eventlist, nevents)
      if (!park_worker(c, a[1], static_cast<int>(a[2]), true))
        return trap::Sys::fail(darwin::EINVAL_);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x010:  // QUEUE_NEWSPISUPP
    case 0x080:  // SET_EVENT_MANAGER_PRIORITY
    case 0x400:  // SETUP_DISPATCH
      return trap::Sys::ok();
    case 0x200:  // SHOULD_NARROW
      return trap::Sys::ok(0);
    default:
      ILOG(kMissing, "workq_kernreturn op %#x", op);
      return trap::Sys::fail(darwin::ENOTSUP_);
  }
}

}  // namespace idroid::threads
