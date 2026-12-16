// SPDX-License-Identifier: GPL-3.0-or-later

#include "threads.h"

#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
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

#include "cpu_topo.h"
#include "darwin.h"
#include "log.h"
#include "proc.h"
#include "qos_policy.h"
#include "signals.h"
#include "vm.h"
#include "ipc.h"
#include "lock.h"
#include "kevent.h"


namespace idroid::threads {

Registration g_reg;
bool g_qos_nice = true;
bool g_qos_sched_active = false;
constinit thread_local int8_t t_applied_bg_clamp = -1;

namespace {
int g_base_nice = 0;         // the process's niceness at its start (inherited by forks)
int g_min_nice = 0;          // lowest nice allowed by RLIMIT_NICE
bool g_nice_usable = false;  // qos_nice_init found it may go back to g_base_nice
bool g_e_pin_usable = false; // g_qos_nice && heterogeneous topology with >= kMinECpusForPin E-cores

// Process-local per-thread scheduling state, keyed by Mach thread port for cross-thread
// QoS overrides and Mach thread_policy_set/get without changing ThreadHost layout.
// Lock order is strictly g_thread_slots_lock -> slot.apply_lock.
struct ThreadSlot {
  std::atomic<uint8_t> in_use{0};
  std::atomic<uint64_t> gen{0};         // monotonic across allocations/resets to validate t_slot TLS
  std::atomic<uint64_t> exec_epoch{0};  // image epoch; pre-exec surviving siblings cannot alias new ports
  std::atomic<uint32_t> port{0};
  std::atomic<int32_t> host_tid{0};
  std::atomic<uint8_t> base_qos{0};
  std::atomic<uint8_t> override_qos{0};
  std::atomic<uint8_t> dispatch_override_qos{0};
  std::atomic<uint8_t> thread_bg{0};
  std::atomic<uint8_t> rt_policy{0};
  qos_policy::ExplicitOverrideTable explicit_overrides;
  // All-zero defaults keep g_thread_slots[1024] in .bss; reset_slot_fields() populates
  // non-zero defaults (rt_*, applied_nice = INT_MIN, applied_e_pinned = -1) on allocation.
  uint32_t rt_period = 0;
  uint32_t rt_computation = 0;
  uint32_t rt_constraint = 0;
  uint32_t rt_preemptible = 0;
  uint32_t rt_priority = 0;
  Lock apply_lock;
  int applied_nice = 0;
  int8_t applied_e_pinned = 0;  // -1 unknown (force first sync), 0 all_mask, 1 e_mask
};

constexpr int kMaxThreadSlots = 1024;
ThreadSlot g_thread_slots[kMaxThreadSlots];
std::atomic<int> g_thread_slots_hi{0};  // high-water mark of allocated slot indices
Lock g_thread_slots_lock;
std::atomic<uint64_t> g_exec_epoch{0};
thread_local ThreadSlot* t_slot = nullptr;
thread_local uint64_t t_slot_gen = 0;

void reset_slot_fields(ThreadSlot& s, bool after_fork = false) {
  s.exec_epoch.store(0, std::memory_order_relaxed);
  s.port.store(0, std::memory_order_relaxed);
  s.host_tid.store(0, std::memory_order_relaxed);
  s.base_qos.store(0, std::memory_order_relaxed);
  s.override_qos.store(0, std::memory_order_relaxed);
  s.dispatch_override_qos.store(0, std::memory_order_relaxed);
  s.thread_bg.store(0, std::memory_order_relaxed);
  s.rt_policy.store(0, std::memory_order_relaxed);
  if (after_fork)
    s.explicit_overrides.reset_after_fork();
  else
    s.explicit_overrides.clear();
  s.rt_period = 0;
  s.rt_computation = 120000;
  s.rt_constraint = 240000;
  s.rt_preemptible = 1;
  s.rt_priority = qos_policy::kDefaultRtPriority;
  s.applied_nice = INT_MIN;
  s.applied_e_pinned = -1;
}

ThreadSlot* current_self_slot() {
  ThreadSlot* s = t_slot;
  if (!s) return nullptr;
  if (s->gen.load(std::memory_order_acquire) != t_slot_gen ||
      s->in_use.load(std::memory_order_acquire) == 0) {
    t_slot = nullptr;
    t_slot_gen = 0;
    t_applied_bg_clamp = -1;
    return nullptr;
  }
  return s;
}

uint32_t current_thread_port() {
  // Always use host TLS first: calling current_thread() on a regular bionic pthread stack
  // probes (sp & ~(256 KiB - 1)), which can fault on its guard page.
  ThreadHost* th = idroid_thread_host_for_enter();
  return th ? __atomic_load_n(&th->thread_port, __ATOMIC_ACQUIRE) : 0;
}

ThreadSlot* ensure_self_slot(uint32_t port_hint = 0) {
  const uint64_t epoch = g_exec_epoch.load(std::memory_order_acquire);
  if (ThreadSlot* s = current_self_slot()) {
    if (s->exec_epoch.load(std::memory_order_acquire) == epoch) {
      if (!port_hint && s->port.load(std::memory_order_relaxed) == 0)
        port_hint = current_thread_port();
      if (port_hint && s->port.load(std::memory_order_relaxed) != port_hint)
        s->port.store(port_hint, std::memory_order_release);
    }
    return s;
  }
  if (!port_hint) port_hint = current_thread_port();
  const int32_t tid = static_cast<int32_t>(syscall(SYS_gettid));
  Hold h(g_thread_slots_lock);
  for (int i = 0; i < kMaxThreadSlots; ++i) {
    ThreadSlot& s = g_thread_slots[i];
    if (s.in_use.load(std::memory_order_relaxed) != 0) continue;
    // Raise the high-water mark before touching s.apply_lock or fields so a concurrent
    // fork() from another thread never skips resetting this slot in reset_after_fork().
    if (i + 1 > g_thread_slots_hi.load(std::memory_order_relaxed))
      g_thread_slots_hi.store(i + 1, std::memory_order_seq_cst);
    Hold ah(s.apply_lock);
    reset_slot_fields(s);
    const uint64_t next_gen = s.gen.fetch_add(1, std::memory_order_acq_rel) + 1;
    s.exec_epoch.store(g_exec_epoch.load(std::memory_order_acquire), std::memory_order_relaxed);
    s.host_tid.store(tid, std::memory_order_relaxed);
    s.port.store(port_hint, std::memory_order_relaxed);
    s.in_use.store(1, std::memory_order_release);
    t_slot = &s;
    t_slot_gen = next_gen;
    t_applied_bg_clamp = -1;
    return &s;
  }
  return nullptr;
}

void release_self_slot() {
  ThreadSlot* s = t_slot;
  const uint64_t gen = t_slot_gen;
  if (!s) return;
  t_slot = nullptr;
  t_slot_gen = 0;
  t_applied_bg_clamp = -1;
  Hold h(g_thread_slots_lock);
  Hold ah(s->apply_lock);
  if (s->in_use.load(std::memory_order_relaxed) == 0 ||
      s->gen.load(std::memory_order_relaxed) != gen) {
    return;
  }
  s->gen.fetch_add(1, std::memory_order_acq_rel);
  reset_slot_fields(*s);
  s->in_use.store(0, std::memory_order_release);
}

// Caller holds slot->apply_lock.
void apply_slot_locked(ThreadSlot* slot) {
  if (!slot || !g_qos_sched_active) return;
  const int32_t tid = slot->host_tid.load(std::memory_order_acquire);
  if (tid <= 0) return;

  const uint8_t ov1 = slot->override_qos.load(std::memory_order_acquire);
  const uint8_t ov2 = slot->dispatch_override_qos.load(std::memory_order_acquire);
  qos_policy::ThreadSchedState st{};
  st.base_qos = slot->base_qos.load(std::memory_order_acquire);
  st.override_qos = ov1 > ov2 ? ov1 : ov2;
  st.thread_bg = slot->thread_bg.load(std::memory_order_acquire) != 0;
  st.rt_policy = slot->rt_policy.load(std::memory_order_acquire) != 0;

  const cpu_topo::Info& topo = cpu_topo::info();
  const bool proc_bg = proc::bg_clamp_self();
  const qos_policy::SchedDecision d =
      qos_policy::eval_sched(st, proc_bg, topo, g_base_nice, g_min_nice);

  if (g_nice_usable && d.nice != slot->applied_nice) {
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(tid), d.nice) == 0) slot->applied_nice = d.nice;
  }
  if (g_e_pin_usable) {
    const int8_t want_pin = d.pin_e ? 1 : 0;
    const int8_t cur_pin = slot->applied_e_pinned;
    if (want_pin != cur_pin) {
      const cpu_set_t& mask = d.pin_e ? topo.e_mask : topo.all_mask;
      if (sched_setaffinity(tid, sizeof mask, &mask) == 0) {
        slot->applied_e_pinned = want_pin;
      } else if (d.pin_e && errno == EINVAL && cur_pin < 0) {
        // E-cores unavailable right now (e.g., restricted cpuset); do not mark pinned.
        slot->applied_e_pinned = 0;
      }
    }
  }
  if (slot == t_slot) t_applied_bg_clamp = proc_bg ? 1 : 0;
}

void apply_slot(ThreadSlot* slot) {
  if (!slot) return;
  Hold ah(slot->apply_lock);
  apply_slot_locked(slot);
}

// Run `fn(ThreadSlot&)` on either the calling thread (when kport is 0 or self) or the peer
// thread matching kport in this process. Caller's `fn` runs with slot.apply_lock held.
template <typename Fn>
bool with_thread_slot(uint32_t kport, Fn&& fn) {
  const uint32_t self_port = current_thread_port();
  if (kport == 0 || (self_port != 0 && kport == self_port)) {
    ThreadSlot* s = ensure_self_slot(self_port);
    if (!s) return false;
    Hold ah(s->apply_lock);
    fn(*s);
    return true;
  }
  const uint64_t epoch = g_exec_epoch.load(std::memory_order_acquire);
  Hold h(g_thread_slots_lock);
  const int hi = g_thread_slots_hi.load(std::memory_order_acquire);
  for (int i = 0; i < hi; ++i) {
    ThreadSlot& s = g_thread_slots[i];
    if (s.in_use.load(std::memory_order_acquire) == 0) continue;
    if (s.exec_epoch.load(std::memory_order_acquire) != epoch) continue;
    if (s.port.load(std::memory_order_acquire) != kport) continue;
    Hold ah(s.apply_lock);
    if (s.in_use.load(std::memory_order_relaxed) == 0 ||
        s.exec_epoch.load(std::memory_order_relaxed) != epoch ||
        s.port.load(std::memory_order_relaxed) != kport)
      continue;
    fn(s);
    return true;
  }
  return false;
}

void qos_nice_wq_apply(uint32_t qos, uint32_t port) {
  ThreadSlot* s = ensure_self_slot(port);
  if (!s) return;
  Hold ah(s->apply_lock);
  s->base_qos.store(qos <= qos_policy::kQosUserInteractive ? static_cast<uint8_t>(qos) : 0,
                    std::memory_order_release);
  s->explicit_overrides.clear();
  s->override_qos.store(0, std::memory_order_release);
  s->dispatch_override_qos.store(0, std::memory_order_release);
  s->thread_bg.store(0, std::memory_order_release);
  s->rt_policy.store(0, std::memory_order_release);
  s->rt_priority = qos_policy::kDefaultRtPriority;
  apply_slot_locked(s);
}
}  // namespace

void qos_nice_init() {
  bool nice_ok = false;
  errno = 0;
  const int base = getpriority(PRIO_PROCESS, 0);
  if (!(base == -1 && errno)) {
    // Going back up to the base takes RLIMIT_NICE (Android's init gives every process 40).
    struct rlimit rl = {};
    if (getrlimit(RLIMIT_NICE, &rl) == 0) {
      const int min_nice = qos_policy::min_nice_from_rlimit(rl.rlim_cur);
      const bool back = min_nice <= base;
      g_base_nice = base;
      g_min_nice = min_nice;
      nice_ok = g_qos_nice && back;
      if (g_qos_nice && !back)
        logf("ikernel: QoS niceness off: RLIMIT_NICE %ld would not let a thread back to nice %d",
             static_cast<long>(rl.rlim_cur), base);
    }
  }
  g_nice_usable = nice_ok;
  g_e_pin_usable = g_qos_nice && qos_policy::can_pin_e(cpu_topo::info());
  g_qos_sched_active = g_nice_usable || g_e_pin_usable;
}

void qos_nice_apply(uint32_t qos) {
  ThreadSlot* s = ensure_self_slot();
  if (!s) return;
  Hold ah(s->apply_lock);
  s->base_qos.store(qos <= qos_policy::kQosUserInteractive ? static_cast<uint8_t>(qos) : 0,
                    std::memory_order_release);
  apply_slot_locked(s);
}

void qos_nice_background(bool background) {
  ThreadSlot* s = ensure_self_slot();
  if (!s) return;
  Hold ah(s->apply_lock);
  s->thread_bg.store(background ? 1 : 0, std::memory_order_release);
  apply_slot_locked(s);
}

bool qos_nice_is_background() {
  ThreadSlot* s = current_self_slot();
  return s && s->thread_bg.load(std::memory_order_acquire) != 0;
}

void qos_nice_refresh() {
  if (!g_qos_sched_active) return;
  apply_slot(ensure_self_slot());
}

void qos_nice_refresh_process() {
  if (!g_qos_sched_active) return;
  ensure_self_slot();
  Hold h(g_thread_slots_lock);
  const int hi = g_thread_slots_hi.load(std::memory_order_acquire);
  for (int i = 0; i < hi; ++i) {
    ThreadSlot& s = g_thread_slots[i];
    if (s.in_use.load(std::memory_order_acquire) == 0) continue;
    Hold ah(s.apply_lock);
    if (s.in_use.load(std::memory_order_relaxed) != 0) apply_slot_locked(&s);
  }
}

void qos_nice_sync_process_clamp_slow() {
  if (!g_qos_sched_active) return;
  ThreadSlot* s = current_self_slot();
  if (!s) {
    const int8_t cur = proc::bg_clamp_self() ? 1 : 0;
    if (cur == 0) {
      t_applied_bg_clamp = 0;
      return;
    }
    s = ensure_self_slot();
    if (!s) {
      // Slot table full: cache cur so this thread does not keep entering the slow path.
      t_applied_bg_clamp = cur;
      return;
    }
  }
  Hold ah(s->apply_lock);
  if (s->gen.load(std::memory_order_relaxed) != t_slot_gen ||
      s->in_use.load(std::memory_order_relaxed) == 0) {
    t_applied_bg_clamp = -1;
    return;
  }
  apply_slot_locked(s);
}

void qos_nice_register_port(uint32_t thread_port) { (void)ensure_self_slot(thread_port); }

void qos_nice_on_exec(uint32_t thread_port) {
  // Advance image epoch before clearing stale ports so surviving pre-exec host threads
  // (from execve / POSIX_SPAWN_SETEXEC) can neither match peer lookups nor re-publish
  // their old Mach port names while keeping their own ThreadSlot ownership intact.
  const uint64_t epoch = g_exec_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
  ThreadSlot* self_slot = current_self_slot();
  {
    Hold h(g_thread_slots_lock);
    const int hi = g_thread_slots_hi.load(std::memory_order_acquire);
    for (int i = 0; i < hi; ++i) {
      ThreadSlot& slot = g_thread_slots[i];
      if (&slot == self_slot) continue;
      if (slot.in_use.load(std::memory_order_relaxed) == 0) continue;
      Hold ah(slot.apply_lock);
      if (slot.in_use.load(std::memory_order_relaxed) != 0)
        slot.port.store(0, std::memory_order_release);
    }
  }
  ThreadSlot* s = ensure_self_slot();
  if (!s) return;
  Hold ah(s->apply_lock);
  const int32_t tid = static_cast<int32_t>(syscall(SYS_gettid));
  reset_slot_fields(*s);
  s->exec_epoch.store(epoch, std::memory_order_release);
  s->host_tid.store(tid, std::memory_order_relaxed);
  s->port.store(thread_port, std::memory_order_release);
  t_applied_bg_clamp = -1;
  apply_slot_locked(s);
}

uint32_t bsdthread_ctl_get_qos(uint32_t kport) {
  uint8_t qos = 0;
  with_thread_slot(kport, [&qos](ThreadSlot& s) {
    qos = s.base_qos.load(std::memory_order_acquire);
  });
  return qos_policy::encode_pthread_priority_qos(qos);
}

void bsdthread_ctl_qos_override_start(uint32_t kport, uint64_t pthread_priority, uint64_t resource) {
  const uint8_t qos = qos_policy::decode_pthread_priority_qos(pthread_priority);
  if (qos == 0) return;
  with_thread_slot(kport, [qos, resource](ThreadSlot& s) {
    const uint8_t max_ov = s.explicit_overrides.add(resource, qos);
    s.override_qos.store(max_ov, std::memory_order_release);
    apply_slot_locked(&s);
  });
}

void bsdthread_ctl_qos_override_end(uint32_t kport, uint64_t resource) {
  with_thread_slot(kport, [resource](ThreadSlot& s) {
    const uint8_t max_ov = s.explicit_overrides.remove(resource);
    s.override_qos.store(max_ov, std::memory_order_release);
    apply_slot_locked(&s);
  });
}

void bsdthread_ctl_set_self(uint64_t pthread_priority, uint64_t flags) {
  ThreadSlot* s = ensure_self_slot();
  if (!s) return;
  Hold ah(s->apply_lock);
  if (flags & (qos_policy::kPthreadSetSelfQosFlag | qos_policy::kPthreadSetSelfQosOverrideFlag)) {
    const uint8_t req_qos = qos_policy::decode_pthread_priority_qos(pthread_priority);
    const uint8_t ovr_qos = qos_policy::decode_pthread_priority_override_qos(pthread_priority);
    const bool has_ovr_flag = (pthread_priority & qos_policy::kPthreadPriorityOverrideQosFlag) != 0;
    if (flags & qos_policy::kPthreadSetSelfQosOverrideFlag) {
      // Cooperative workers carry both req QoS and dispatch override QoS in pthread_priority_t;
      // merge the override as a saturating max under apply_lock so concurrent dispatch overrides win.
      if (ovr_qos != 0 && (pthread_priority & qos_policy::kPthreadPriorityCooperativeFlag) != 0) {
        s->base_qos.store(req_qos, std::memory_order_release);
        const uint8_t cur = s->dispatch_override_qos.load(std::memory_order_relaxed);
        if (ovr_qos > cur) s->dispatch_override_qos.store(ovr_qos, std::memory_order_release);
      }
    } else if (!has_ovr_flag) {
      s->base_qos.store(req_qos, std::memory_order_release);
    }
  } else if (flags == 0 && pthread_priority != 0 &&
             (pthread_priority & qos_policy::kPthreadPriorityOverrideQosFlag) == 0) {
    s->base_qos.store(qos_policy::decode_pthread_priority_qos(pthread_priority),
                      std::memory_order_release);
  }
  if (flags & qos_policy::kPthreadSetSelfTimeshareFlag) {
    s->rt_policy.store(0, std::memory_order_release);
  }
  apply_slot_locked(s);
}

void bsdthread_ctl_qos_override_reset() {
  // XNU BSDTHREAD_CTL_QOS_OVERRIDE_RESET clears only the workqueue dispatch override,
  // leaving explicit QOS_OVERRIDE_START overrides intact until their matching END calls.
  ThreadSlot* s = ensure_self_slot();
  if (!s) return;
  Hold ah(s->apply_lock);
  s->dispatch_override_qos.store(0, std::memory_order_release);
  apply_slot_locked(s);
}

void bsdthread_ctl_qos_override_dispatch(uint32_t kport, uint64_t pthread_priority) {
  const uint8_t qos = qos_policy::decode_pthread_priority_qos(pthread_priority);
  with_thread_slot(kport, [qos](ThreadSlot& s) {
    if (qos == 0) {
      s.dispatch_override_qos.store(0, std::memory_order_release);
    } else {
      const uint8_t cur = s.dispatch_override_qos.load(std::memory_order_relaxed);
      if (qos > cur) s.dispatch_override_qos.store(qos, std::memory_order_release);
    }
    apply_slot_locked(&s);
  });
}

// Weak-referenced by kernel/mig.cpp so host tests linking mig.o without threads.o still link.
bool mig_thread_policy_set(uint32_t thread_port, uint32_t flavor, const uint32_t* info,
                           uint32_t count) {
  if (flavor == 1 /*THREAD_STANDARD_POLICY / THREAD_EXTENDED_POLICY*/) {
    if (count > 0 && !info) return false;
    with_thread_slot(thread_port, [](ThreadSlot& s) {
      // Both THREAD_STANDARD_POLICY (count == 0) and THREAD_EXTENDED_POLICY (count >= 1)
      // leave real-time mode in XNU.
      s.rt_policy.store(0, std::memory_order_release);
      apply_slot_locked(&s);
    });
    return true;
  }
  if (flavor == 2 /*THREAD_TIME_CONSTRAINT_POLICY*/ ||
      flavor == 10 /*THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY*/) {
    qos_policy::RtPolicyParams rt{};
    if (!qos_policy::decode_rt_policy(flavor, info, count, &rt)) return false;
    with_thread_slot(thread_port, [&rt](ThreadSlot& s) {
      s.rt_period = rt.period;
      s.rt_computation = rt.computation;
      s.rt_constraint = rt.constraint;
      s.rt_preemptible = rt.preemptible;
      s.rt_priority = rt.priority;
      s.rt_policy.store(1, std::memory_order_release);
      apply_slot_locked(&s);
    });
    return true;
  }
  if (flavor == 5 /*THREAD_BACKGROUND_POLICY*/) {
    if (!info || count < 1) return false;
    with_thread_slot(thread_port, [info](ThreadSlot& s) {
      s.thread_bg.store(qos_policy::decode_thread_bg_policy(info[0]) ? 1 : 0,
                        std::memory_order_release);
      apply_slot_locked(&s);
    });
    return true;
  }
  return true;
}

bool mig_thread_policy_get(uint32_t thread_port, uint32_t flavor, uint32_t* info,
                           uint32_t* is_default) {
  bool handled = false;
  with_thread_slot(thread_port, [flavor, info, is_default, &handled](ThreadSlot& s) {
    if (flavor == 1 /*THREAD_EXTENDED_POLICY*/) {
      // Per XNU thread_policy.c, RT threads report default timeshare=1 with is_default=1.
      info[0] = 1;
      *is_default = s.rt_policy.load(std::memory_order_acquire) != 0 ? 1u : 0u;
      handled = true;
    } else if (flavor == 2 /*THREAD_TIME_CONSTRAINT_POLICY*/ ||
               flavor == 10 /*THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY*/) {
      if (s.rt_policy.load(std::memory_order_acquire) != 0) {
        info[0] = s.rt_period;
        info[1] = s.rt_computation;
        info[2] = s.rt_constraint;
        info[3] = s.rt_preemptible;
        if (flavor == 10) info[4] = s.rt_priority;
        *is_default = 0;
        handled = true;
      }
    } else if (flavor == 5 /*THREAD_BACKGROUND_POLICY*/) {
      info[0] = qos_policy::encode_thread_bg_policy(
          s.thread_bg.load(std::memory_order_acquire) != 0);
      handled = true;
    }
  });
  return handled;
}

void mig_qos_nice_refresh() { qos_nice_refresh_process(); }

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
};
void park_until_request(Worker* w);
bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r);
void sync_worker_port(ThreadHost* th, Worker* w);

void* host_thread_main(void* arg) {
  Start s = *static_cast<Start*>(arg);
  delete static_cast<Start*>(arg);
  ThreadHost* th = thread_prepare();
  guest_signals_set_mask(th, s.sigmask);
  th->thread_port_key = s.port_key;
  __atomic_store_n(&th->thread_port, s.port, __ATOMIC_RELEASE);
  ILOG(kTrap, "  thread port %#x is host tid %d", s.port, th->host_tid);
  // Register the new thread's slot with applied_e_pinned = -1 so its first scheduling apply
  // always reconciles Linux affinity, even if the creator's mask changed right before pthread_create.
  (void)ensure_self_slot(s.port);
  if (!s.worker) qos_nice_apply(s.initial_qos);
  if (s.worker) {
    t_worker = s.worker;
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
  if (hold) qos_nice_sync_process_clamp(proc::bg_clamp_self());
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

uint32_t upcall_from_priority(uint64_t pp) {
  const uint8_t decoded = qos_policy::decode_pthread_priority_qos(pp);
  const uint32_t qos = decoded ? decoded : qos_policy::kQosDefault;
  uint32_t f = 0x00040000 /*NEWSPI*/ | 0x00004000 /*PRIO_QOS*/ | (qos & 0xfff);
  if (pp & 0x80000000ull) f |= 0x00010000;  // OVERCOMMIT
  // The cooperative pool (Swift concurrency): the worker must come up marked as such,
  // or libdispatch drains the ordinary root queue of that QoS and the tasks never run.
  if (pp & 0x08000000ull) f |= 0x01000000;  // _PTHREAD_PRIORITY_COOPERATIVE_FLAG -> WQ_FLAG_THREAD_COOPERATIVE
  return f;
}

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
  // transient override/BG state from the previous work item and apply the new QoS.
  qos_nice_wq_apply((flags & 0x00004000 /*PRIO_QOS*/) ? (flags & 0xfff) : 0, w.port);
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
    th->thread_port_key = w->port_key;
    __atomic_store_n(&th->thread_port, cur, __ATOMIC_RELEASE);
  }
  if (old_port != cur) {
    if (w->serving_wl && w->serving_wl != ~0ull)
      kevent::workloop_rebind_thread(w->serving_wl, old_port, cur);
    w->port = cur;
    if (ThreadSlot* s = current_self_slot()) {
      if (s->exec_epoch.load(std::memory_order_acquire) ==
          g_exec_epoch.load(std::memory_order_acquire))
        s->port.store(cur, std::memory_order_release);
    }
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
  const uint8_t decoded = qos_policy::decode_pthread_priority_qos(static_cast<uint32_t>(qos));
  const uint32_t q = decoded ? decoded : qos_policy::kQosDefault;
  ILOG(kTrap, "  workq: workloop %#llx request qos %u", (unsigned long long)id, q);
  Hold h(g_wq_lock);
  Request rq{0x00040000 | 0x00004000 | q | kFlagKevent | kFlagWorkloop, id};
  start_worker(rq);
}

void reset_after_fork() {
  t_worker = nullptr;
  t_slot = nullptr;
  t_slot_gen = 0;
  t_applied_bg_clamp = -1;
  new (&g_thread_slots_lock) Lock();
  // Only wipe slots ever touched in the parent to avoid faulting untouched CoW pages.
  const int hi = g_thread_slots_hi.load(std::memory_order_acquire);
  const int n = hi < 0 ? 0 : (hi > kMaxThreadSlots ? kMaxThreadSlots : hi);
  for (int i = 0; i < n; ++i) {
    auto& s = g_thread_slots[i];
    new (&s.apply_lock) Lock();
    s.gen.fetch_add(1, std::memory_order_relaxed);
    s.in_use.store(0, std::memory_order_relaxed);
    reset_slot_fields(s, /*after_fork=*/true);
  }
  g_thread_slots_hi.store(0, std::memory_order_relaxed);
  if (g_qos_sched_active) {
    if (ThreadSlot* s = ensure_self_slot()) {
      Hold ah(s->apply_lock);
      apply_slot_locked(s);
    }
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
  // kill_others() leaves sibling host threads alive, so never reconstruct g_thread_slots_lock
  // or recycle live slots here; exec_image() resets self and clears stale ports under lock.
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
  threads_retired_reset();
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

int spawn(const GuestRegs& r, uint32_t port, bool suspended, uint8_t initial_qos) {
  sem_t ready;
  if (sem_init(&ready, 0, 0)) return errno;
  auto* s = new Start{r, port, ipc::kobject_key(port, mig::Kobj::kThread)};
  s->ready = &ready;
  s->suspended = suspended;
  s->initial_qos = initial_qos;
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
  const uint8_t initial_qos = qos_policy::decode_bsdthread_create_qos(flags);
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
  if (int err = spawn(r, port, suspended, initial_qos)) {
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
  // Release our scheduling slot before dropping the thread port or parking the main thread
  // in dispatch_main so recycled thread ports never alias an exited or parked slot.
  release_self_slot();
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
