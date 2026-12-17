// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Darwin QoS, priority, I/O policy, Mach thread policy ABI, and live
// signals.cpp retirement/fork synchronization across the compiled kernel TUs
// (threads.cpp, signals.cpp, mig.cpp, bsd_fs.cpp, bsd_misc.cpp, proc.cpp):
//   - getpriority / setpriority (PRIO_DARWIN_THREAD with QoS removal -2 & static EPERM,
//     PRIO_DARWIN_PROCESS/ROLE cred checks on both get and set (including self under
//     assumed identity), cross-process external BG readback, PROC_FLAG_APPLICATION ENOTSUP
//     on PRIO_DARWIN_ROLE, signal-free cross-process NiceTable reconciliation across poll(),
//     overlapping BG/FG transitions, and immediate fork+background with live parent workers)
//   - iopolicysys (IOPOL_TYPE_DISK tier-0 normalization, QoS stripping -2 before IMPORTANT
//     normalization, static workqueue EINVAL, DEFAULT/PASSIVE preservation, iOS vs macOS)
//   - MIG thread_policy_set / thread_policy_get (STANDARD, EXTENDED, TIME_CONSTRAINT,
//     PRECEDENCE, AFFINITY ENOTSUP, internal/external BACKGROUND split, LATENCY/THROUGHPUT,
//     QOS get-only, KERN_POLICY_STATIC on static workers, stale keys, remote ports)
//   - bsdthread_ctl (6-bit ffs QoS mask, relpri validation, SET_SELF eligibility EPERM/
//     EINVAL/ENOTSUP and cooperative vs ordinary pool transitions, START/END with >32
//     overflow resources, DISPATCH ulock owner check & EPERM, RESET EPERM, base_qos==0
//     non-demotion, and production signals.cpp retirement + concurrent proc::fork() stress).
//   scripts/test-host.sh
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "../../kernel/battery.h"
#include "../../kernel/darwin.h"
#include "../../kernel/fileport.h"
#include "../../kernel/gpu.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/iokit.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/ipc.h"
#include "../../kernel/kevent.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/torch.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"
#include "../../kernel/wifi.h"

namespace idroid {

uint32_t g_log_mask = 0;
char g_exe_path[1024] = "qostest";

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}

[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

namespace {
constexpr uint32_t kSelfPort = 0x5003;
constexpr uint32_t kPeerPort = 0x5103;
constexpr uint32_t kWorkerPort = 0x5203;
constexpr uint32_t kDeadPort = 0x9999;
constexpr uint32_t kRemotePort = 0x6003;
constexpr uint32_t kStressPort = 0x7003;
constexpr uint64_t kSelfKey = 0x1001ull;
constexpr uint64_t kPeerKey = 0x2002ull;
constexpr uint64_t kWorkerKey = 0x3003ull;
constexpr uint64_t kDeadKey = 0x9009ull;
constexpr uint64_t kStressKey = 0x7007ull;

std::atomic<uint64_t> g_peer_key_override{kPeerKey};
std::atomic<int> g_next_task_slot{1};
bool g_test_mac = false;
}  // namespace

// Stubs for unused switch arms in mig.cpp, proc::fork() hooks, and copy_in/copy_out.
namespace vm {
int map_anon(uint64_t*, uint64_t, uint64_t, uint32_t, int) { return 1; }
int protect(uint64_t, uint64_t, int) { return 0; }
int deallocate(uint64_t, uint64_t) { return 0; }
bool write_held(uint64_t) { return false; }
uint64_t mapped_bytes() { return 0; }
int reclaim_allocate(uint32_t, uint32_t, uint64_t*, uint64_t*) { return 4; }
int reclaim_flush(uint32_t, uint64_t*, uint64_t*) { return 4; }
int reclaim_resize(uint32_t, uint64_t*, uint64_t*) { return 4; }
int reclaim_query(uint64_t*, uint64_t*) { return 4; }
void before_fork() {}
void after_fork() {}
}  // namespace vm

namespace ipc {
int current_task() { return 0; }
int32_t pid_of_task(int) { return proc::self_pid(); }
int task_create_for_spawn(int32_t, int, bool) { return g_next_task_slot.fetch_add(1); }
void set_task_comm(int, const char*) {}
void become_task(int) {}
void task_destroy(int, int32_t) {}
uint32_t task_port_name(int, int32_t) { return 0; }
int host_special_get(int, uint32_t*) { return 4; }
int host_special_set(int, uint32_t) { return 0; }
int special_port_get(int, int, uint32_t*) { return 4; }
int special_port_set(int, int, uint32_t) { return 0; }
uint32_t semaphore_create(int32_t) { return 0; }
uint64_t semaphore_destroy(uint32_t) { return 0; }
void eventlink_create(uint32_t[2]) {}
uint64_t eventlink_destroy(uint32_t) { return 0; }
uint64_t eventlink_associate(uint32_t, uint8_t) { return 0; }
int registered_get(int, int, uint32_t*) { return 4; }
int registered_set(int, int, uint32_t) { return 0; }
int port_deallocate(uint32_t) { return 0; }
int port_destroy(int, uint32_t, int32_t) { return 0; }
int port_get_refs(int, uint32_t, uint32_t, uint32_t*) { return 4; }
int port_get_context(uint32_t, uint64_t*) { return 4; }
int port_set_context(uint32_t, uint64_t) { return 0; }
int port_extract_right(int, int32_t, uint32_t, uint32_t, uint32_t*, uint32_t*) { return 4; }
mig::Kobj kobject_of(uint32_t, uint64_t*) { return mig::Kobj::kNone; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return kSelfPort; }
uint32_t kobject_copyout_send(uint64_t, mig::Kobj) { return 0; }
bool audit_session_has_port(int32_t) { return false; }
uint64_t kobject_key(uint32_t name, mig::Kobj kind) {
  if (kind != mig::Kobj::kThread) return 0;
  if (name == kSelfPort) return kSelfKey;
  if (name == kPeerPort) return g_peer_key_override.load(std::memory_order_acquire);
  if (name == kWorkerPort) return kWorkerKey;
  if (name == kDeadPort) return kDeadKey;
  if (name == kStressPort) return kStressKey;
  // Remote-task kThread ports (kRemotePort) return 0 because owner_task != g_task.
  return 0;
}
void processor_set_counts(uint32_t& tasks, uint32_t& threads) { tasks = 1; threads = 1; }
bool port_space_basic_info(int, uint32_t& table_size, uint32_t& inuse) { table_size = 0; inuse = 0; return false; }
void set_reclaim_buffer(uint64_t, uint64_t) {}
bool get_reclaim_buffer(int, uint64_t*, uint64_t*) { return false; }
}  // namespace ipc

namespace memobj {
int make_entry(uint64_t*, uint64_t, uint32_t, uint32_t, uint32_t*) { return 4; }
int map_entry(uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int) { return 4; }
int map_entry_remote(int, uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int) { return 4; }
int remap_remote(int, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int*, int*) { return 4; }
int remap(uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int*, int*) { return 4; }
int vm_copy(uint64_t, uint64_t, uint64_t) { return 4; }
Ledger ledger_of(uint64_t) { return Ledger::kNone; }
int logical_prot(uint64_t, int p) { return p; }
bool cow_fault(uint64_t) { return false; }
bool prepare_write(uint64_t, uint64_t) { return false; }
bool region(uint64_t, Region*) { return false; }
}  // namespace memobj

namespace identity {
bool ios() { return !g_test_mac; }
bool mac() { return g_test_mac; }
}  // namespace identity

namespace iokit {
bool serve(mig::Kobj, const mig::Request&, mig::ReplySpec&) { return false; }
void reset_after_fork() {}
}  // namespace iokit

namespace kevent {
void watch_processes() {}
void reset_after_fork() {}
}  // namespace kevent

namespace gpu {
void before_fork() {}
void after_fork(bool) {}
void reset_after_fork() {}
}  // namespace gpu

namespace iosurface {
void before_fork() {}
void after_fork(bool) {}
void reset_after_fork() {}
void finish_fork_cleanup() {}
}  // namespace iosurface

namespace battery {
void before_fork() {}
void after_fork(bool) {}
}  // namespace battery

namespace torch {
void release_process(int32_t) {}
void before_fork() {}
void after_fork(bool) {}
}  // namespace torch

namespace wifi {
void before_fork() {}
void after_fork(bool) {}
}  // namespace wifi

namespace fileport {
void before_fork() {}
void after_fork(bool) {}
}  // namespace fileport

namespace hostlink {
void battery_before_fork() {}
void battery_after_fork(bool) {}
void volume_before_fork() {}
void volume_after_fork(bool) {}
void torch_before_fork() {}
void torch_after_fork(bool) {}
void wifi_before_fork() {}
void wifi_after_fork(bool) {}
}  // namespace hostlink

namespace isa_compat {
void note_copy(uint64_t, uint64_t, uint64_t) {}
}  // namespace isa_compat

namespace trap {
void task_counters(int, uint8_t (&)[96], bool) {}
bool entitlement(const char*, const char*, char*, size_t) { return false; }
void reset_sync_after_fork() {}
void reset_fd_slots_after_fork() {}
void open_before_fork() {}
void open_after_fork(bool) {}
void necp_before_fork() {}
void necp_after_fork() {}
void necp_reset(NecpReset) {}
static uint64_t g_bad_addr = 0xdeadbeefull;
static bool is_bad_addr(uint64_t p) { return !p || (p >= g_bad_addr && p < g_bad_addr + 0x1000); }
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (is_bad_addr(src)) return false;
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (is_bad_addr(dst)) return false;
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}  // namespace trap

}  // namespace idroid

using namespace idroid;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok   %s\n", what);
  }
}

constexpr uint32_t kMigThreadPolicySet = 3617;
constexpr uint32_t kMigThreadPolicyGet = 3618;
constexpr uint64_t kQosRemovedRet = static_cast<uint64_t>(static_cast<int64_t>(-2));

int32_t mig_policy_set(uint32_t port, mig::Kobj kind, uint32_t flavor, const uint32_t* words,
                       uint32_t count, uint32_t wire_count = UINT32_MAX) {
  uint8_t body[8 + 8 + 64] = {};
  static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
  memcpy(body, kNdr, 8);
  memcpy(body + 8, &flavor, 4);
  const uint32_t hdr_cnt = wire_count == UINT32_MAX ? count : wire_count;
  memcpy(body + 12, &hdr_cnt, 4);
  if (count && words) memcpy(body + 16, words, 4 * count);

  mig::Request rq{};
  rq.size = 24 + 16 + 4 * count;
  rq.remote = port;
  rq.local = 0x2003;
  rq.id = kMigThreadPolicySet;
  rq.body = body;
  if (!mig::parse(rq)) return -999;

  trap::Ctx ctx{};
  uint8_t reply[128] = {};
  uint32_t rsize = 0;
  uint64_t notifier = 0;
  mig::serve(ctx, kind, rq, reply, sizeof reply, &rsize, &notifier);
  if (rsize < 36) return -998;
  int32_t ret = -1;
  memcpy(&ret, reply + 32, 4);
  return ret;
}

struct PolicyGetReply {
  int32_t ret = -1;
  uint32_t count = 0;
  uint32_t words[8] = {};
  uint32_t is_default = 0;
};

PolicyGetReply mig_policy_get(uint32_t port, mig::Kobj kind, uint32_t flavor, uint32_t want,
                              uint32_t get_default, uint32_t payload_bytes = 12) {
  uint8_t body[20] = {};
  static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
  memcpy(body, kNdr, 8);
  memcpy(body + 8, &flavor, 4);
  memcpy(body + 12, &want, 4);
  memcpy(body + 16, &get_default, 4);

  mig::Request rq{};
  rq.size = 24 + 8 + payload_bytes;
  rq.remote = port;
  rq.local = 0x2003;
  rq.id = kMigThreadPolicyGet;
  rq.body = body;
  PolicyGetReply out{};
  if (!mig::parse(rq)) return out;

  trap::Ctx ctx{};
  uint8_t reply[256] = {};
  uint32_t rsize = 0;
  uint64_t notifier = 0;
  mig::serve(ctx, kind, rq, reply, sizeof reply, &rsize, &notifier);
  if (rsize < 36) return out;
  memcpy(&out.ret, reply + 32, 4);
  if (out.ret == 0 && rsize >= 44) {
    memcpy(&out.count, reply + 36, 4);
    if (out.count <= 8 && rsize >= 44 + 4 * out.count) {
      if (out.count) memcpy(out.words, reply + 40, 4 * out.count);
      memcpy(&out.is_default, reply + 40 + 4 * out.count, 4);
    }
  }
  return out;
}

trap::Sys call_getprio(int which, uint32_t who) {
  uint64_t a[3] = {static_cast<uint64_t>(which), static_cast<uint64_t>(who), 0};
  return trap::bsd_getpriority(a);
}

trap::Sys call_setprio(int which, uint32_t who, int32_t prio) {
  uint64_t a[3] = {static_cast<uint64_t>(which), static_cast<uint64_t>(who),
                   static_cast<uint64_t>(static_cast<uint32_t>(prio))};
  return trap::bsd_setpriority(a);
}

struct IoPolParam {
  int32_t scope, type, policy;
};

trap::Sys call_iopol(uint64_t cmd, IoPolParam* p) {
  uint64_t a[2] = {cmd, reinterpret_cast<uint64_t>(p)};
  return trap::bsd_iopolicysys(a);
}

trap::Sys call_ctl(uint64_t cmd, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0) {
  uint64_t a[4] = {cmd, a1, a2, a3};
  return threads::bsdthread_ctl(a);
}

uint32_t pp_qos(uint8_t qos, int32_t relpri = 0) {
  return threads::encode_pthread_priority_qos(qos, relpri);
}

bool wait_for_host_nice(int32_t tid, int expected, int timeout_ms = 1000) {
  for (int elapsed = 0; elapsed <= timeout_ms; elapsed += 5) {
    errno = 0;
    int p = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
    if (!(p == -1 && errno) && p == expected) return true;
    struct timespec ts{0, 5 * 1000 * 1000};
    nanosleep(&ts, nullptr);
  }
  return false;
}

// Persistent peer pthread backed by real signals.cpp thread_prepare() / thread_retire().
struct PeerState {
  uint32_t port;
  uint64_t key;
  std::atomic<ThreadHost*> th{nullptr};
  std::atomic<int32_t> tid{0};
  // cmd: 0 idle, 1 check getprio(THREAD)==0 and clear internal BG, 2 exit
  std::atomic<int> cmd{0};
  std::atomic<bool> cmd_ok{false};
  std::atomic<int> cmd_seq{0};
};

void* peer_thread_main(void* arg) {
  auto* ps = static_cast<PeerState*>(arg);
  ThreadHost* th = thread_prepare();
  __atomic_store_n(&th->thread_port_key, ps->key, __ATOMIC_RELEASE);
  __atomic_store_n(&th->thread_port, ps->port, __ATOMIC_RELEASE);
  ps->tid.store(static_cast<int32_t>(syscall(SYS_gettid)), std::memory_order_release);
  ps->th.store(th, std::memory_order_release);
  for (;;) {
    int c = ps->cmd.load(std::memory_order_acquire);
    if (c == 0) {
      struct timespec ts{0, 1000 * 1000};
      nanosleep(&ts, nullptr);
      continue;
    }
    if (c == 2) break;
    if (c == 1) {
      auto g0 = call_getprio(3 /*PRIO_DARWIN_THREAD*/, 0);
      auto s0 = call_setprio(3 /*PRIO_DARWIN_THREAD*/, 0, 0);
      auto g1 = call_getprio(3 /*PRIO_DARWIN_THREAD*/, 0);
      ps->cmd_ok.store(g0.err == 0 && g0.v0 == 0 && s0.err == 0 && s0.v0 == 0 &&
                           g1.err == 0 && g1.v0 == 0,
                       std::memory_order_release);
      ps->cmd.store(0, std::memory_order_release);
      ps->cmd_seq.fetch_add(1, std::memory_order_release);
    }
  }
  threads::qos_nice_on_exit();
  thread_retire();
  return nullptr;
}

// Persistent static workqueue worker pthread backed by real signals.cpp thread_prepare().
struct WorkerState {
  std::atomic<ThreadHost*> th{nullptr};
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::atomic<int> cmd{0};
  std::atomic<int> cmd_done{0};
  std::atomic<bool> ok{false};
};

void* wq_worker_thread_main(void* arg) {
  auto* ws = static_cast<WorkerState*>(arg);
  ThreadHost* th = thread_prepare();
  __atomic_store_n(&th->thread_port_key, kWorkerKey, __ATOMIC_RELEASE);
  __atomic_store_n(&th->thread_port, kWorkerPort, __ATOMIC_RELEASE);
  threads::qos_nice_worker_reset(2 /*BACKGROUND*/, /*manager=*/false);
  ws->th.store(th, std::memory_order_release);
  ws->ready.store(true, std::memory_order_release);
  while (!ws->stop.load(std::memory_order_acquire)) {
    int c = ws->cmd.load(std::memory_order_acquire);
    if (c == 1) {
      // Test worker-local syscalls on a static workqueue thread.
      bool r = true;
      // Item 4: PRIO_DARWIN_THREAD on static workqueue thread -> EPERM without clearing QoS.
      r = r && call_setprio(3, 0, 0x1000).err == darwin::EPERM_;
      r = r && call_setprio(3, 0, 0).err == darwin::EPERM_;
      r = r && th->policy.base_qos == 2 && th->policy.thread_bg_int == 0;
      // Item 5: iopolicysys DISK THREAD on static worker with QoS: DEFAULT/PASSIVE succeed,
      // IMPORTANT/THROTTLE/UTILITY/STANDARD fail with EINVAL (XNU kern_resource.c:2258-2270).
      IoPolParam p0{1, 0, 0 /*DEFAULT*/}, p2{1, 0, 2 /*PASSIVE*/};
      auto r0 = call_iopol(2, &p0);
      auto r2 = call_iopol(2, &p2);
      r = r && r0.err == 0 && r0.v0 == 0 && r2.err == 0 && r2.v0 == 0 && th->policy.base_qos == 2;
      for (int32_t bad_pol : {1 /*IMPORTANT*/, 3 /*THROTTLE*/, 4 /*UTILITY*/, 5 /*STANDARD*/}) {
        IoPolParam pb{1, 0, bad_pol};
        r = r && call_iopol(2, &pb).err == darwin::EINVAL_;
      }
      IoPolParam chk{1, 0, -1};
      r = r && call_iopol(1, &chk).err == 0 && chk.policy == 2 && th->policy.base_qos == 2;
      // Item 9: SET_SELF on ordinary worker accepts ordinary QoS, rejects cooperative flags
      // and overrides with EINVAL, and rejects FIXEDPRIORITY/TIMESHARE with ENOTSUP.
      r = r && call_ctl(0x100, pp_qos(3, -2), 0, 0x1).err == 0 && th->policy.base_qos == 3 &&
          th->policy.qos_relpri == -2;
      const uint64_t coop_plain = pp_qos(3, -2) | 0x08000000ull;
      const uint64_t coop_hi = pp_qos(2) | 0x08000000ull | 0x00800000ull | (1ull << (14 + 5));
      const uint64_t coop_lo = pp_qos(2) | 0x08000000ull | 0x00800000ull | (1ull << (14 + 2));
      r = r && call_ctl(0x100, coop_plain, 0, 0x1).err == darwin::EINVAL_ &&
          th->policy.base_qos == 3;
      r = r && call_ctl(0x100, coop_hi, 0, 0x41).err == darwin::EINVAL_ &&
          th->policy.base_qos == 3 && th->policy.dispatch_override_qos == 0;
      r = r && call_ctl(0x100, 0, 0, 0x4 /*FIXEDPRIORITY*/).err == darwin::ENOTSUP_;
      r = r && call_ctl(0x100, 0, 0, 0x8 /*TIMESHARE*/).err == darwin::ENOTSUP_;
      // Cooperative worker accepts cooperative QoS and monotonic cooperative overrides,
      // and rejects non-cooperative priorities with EINVAL (XNU pthread_workqueue.c:2447-2456).
      threads::qos_nice_worker_reset(2, /*manager=*/false, /*cooperative=*/true);
      r = r && th->policy.workq_cooperative == 1;
      r = r && call_ctl(0x100, pp_qos(4), 0, 0x1).err == darwin::EINVAL_ &&
          th->policy.base_qos == 2;
      r = r && call_ctl(0x100, coop_plain, 0, 0x1).err == 0 &&
          th->policy.base_qos == 3 && th->policy.qos_relpri == -2;
      r = r && call_ctl(0x100, coop_hi, 0, 0x41).err == 0 &&
          th->policy.base_qos == 2 && th->policy.dispatch_override_qos == 6;
      r = r && call_ctl(0x100, coop_lo, 0, 0x41).err == 0 && th->policy.dispatch_override_qos == 6;
      r = r && call_ctl(0x200).err == 0 && th->policy.dispatch_override_qos == 0;
      // Event manager worker rejects both ordinary and cooperative SET_SELF with EINVAL.
      threads::qos_nice_worker_reset(0, /*manager=*/true);
      r = r && call_ctl(0x100, pp_qos(4), 0, 0x1).err == darwin::EINVAL_;
      r = r && call_ctl(0x100, coop_plain, 0, 0x1).err == darwin::EINVAL_;
      // Restore ordinary worker at BACKGROUND(2) for cross-thread 0x400 tests.
      threads::qos_nice_worker_reset(2, /*manager=*/false, /*cooperative=*/false);
      ws->ok.store(r, std::memory_order_release);
      ws->cmd.store(0, std::memory_order_release);
      ws->cmd_done.fetch_add(1, std::memory_order_release);
    } else if (c == 2) {
      // Reset dispatch override from worker thread via 0x200.
      bool r = (call_ctl(0x200).err == 0 && th->policy.dispatch_override_qos == 0);
      ws->ok.store(r, std::memory_order_release);
      ws->cmd.store(0, std::memory_order_release);
      ws->cmd_done.fetch_add(1, std::memory_order_release);
    } else {
      struct timespec ts{0, 1000 * 1000};
      nanosleep(&ts, nullptr);
    }
  }
  threads::qos_nice_on_exit();
  thread_retire();
  return nullptr;
}

// Child threads blocked in real Linux poll() during cross-process BG/role transitions.
struct ChildBgThreadArgs {
  uint32_t qos;
  int wake_fd;
  std::atomic<int32_t> tid{0};
  std::atomic<bool> ready{false};
  std::atomic<int> poll_ret{0};
  std::atomic<int> poll_err{0};
};

void* child_bg_thread_main(void* arg) {
  auto* a = static_cast<ChildBgThreadArgs*>(arg);
  ThreadHost* th = thread_prepare();
  threads::qos_nice_apply(a->qos, 0);
  a->tid.store(th->host_tid, std::memory_order_release);
  a->ready.store(true, std::memory_order_release);
  struct pollfd pfd{a->wake_fd, POLLIN, 0};
  errno = 0;
  int r = poll(&pfd, 1, 5000);
  a->poll_err.store(errno, std::memory_order_release);
  a->poll_ret.store(r, std::memory_order_release);
  threads::qos_nice_on_exit();
  thread_retire();
  return nullptr;
}

// Concurrent cross-process BG/FG hammer worker for overlapping-transition stress.
struct OverlapHammerArgs {
  uint32_t target_gpid;
  bool use_role;
  std::atomic<bool>* go;
  std::atomic<bool> ok{true};
};

void* overlap_hammer_main(void* arg) {
  auto* a = static_cast<OverlapHammerArgs*>(arg);
  while (!a->go->load(std::memory_order_acquire)) sched_yield();
  bool ok = true;
  for (int i = 0; i < 60; ++i) {
    if (a->use_role) {
      ok = ok && call_setprio(6 /*PRIO_DARWIN_ROLE*/, a->target_gpid, (i & 1) ? 1 : 6).err == 0;
    } else {
      ok = ok && call_setprio(4 /*PRIO_DARWIN_PROCESS*/, a->target_gpid, (i & 1) ? 0 : 0x1000).err == 0;
    }
  }
  a->ok.store(ok, std::memory_order_release);
  return nullptr;
}

// Parent live worker for immediate fork+background isolation test.
struct ParentWorkerArgs {
  uint32_t qos;
  std::atomic<int32_t> tid{0};
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
};

void* parent_worker_main(void* arg) {
  auto* a = static_cast<ParentWorkerArgs*>(arg);
  ThreadHost* th = thread_prepare();
  threads::qos_nice_apply(a->qos, 0);
  a->tid.store(th->host_tid, std::memory_order_release);
  a->ready.store(true, std::memory_order_release);
  while (!a->stop.load(std::memory_order_acquire)) {
    struct timespec ts{0, 2 * 1000 * 1000};
    nanosleep(&ts, nullptr);
  }
  threads::qos_nice_on_exit();
  thread_retire();
  return nullptr;
}

// Real signals.cpp thread_prepare() / thread_retire() batch for Item 1 fork-vs-retire stress.
struct RetireBurstState {
  std::atomic<int> prepared{0};
  std::atomic<bool> release{false};
  std::atomic<int> retired{0};
};

void* retire_burst_worker(void* arg) {
  auto* st = static_cast<RetireBurstState*>(arg);
  ThreadHost* th = thread_prepare();
  __atomic_store_n(&th->thread_port_key, kStressKey, __ATOMIC_RELEASE);
  __atomic_store_n(&th->thread_port, kStressPort, __ATOMIC_RELEASE);
  st->prepared.fetch_add(1, std::memory_order_release);
  while (!st->release.load(std::memory_order_acquire)) {
    struct timespec ts{0, 1000 * 1000};
    nanosleep(&ts, nullptr);
  }
  threads::qos_nice_on_exit();
  thread_retire();
  st->retired.fetch_add(1, std::memory_order_release);
  return nullptr;
}

}  // namespace

int main() {
  // Raise RLIMIT_NICE when privileged (mirrors Android init's 40) so real Linux setpriority
  // transitions run on both Android devices and root Linux test environments.
  {
    struct rlimit rl{};
    if (getrlimit(RLIMIT_NICE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < 40) {
      struct rlimit want{40, rl.rlim_max < 40 ? 40 : rl.rlim_max};
      (void)setrlimit(RLIMIT_NICE, &want);
    }
  }
  shm::init();
  proc::init_first(100);
  threads::qos_nice_init();

  errno = 0;
  const int host_base_nice = getpriority(PRIO_PROCESS, 0);
  const bool have_nice_rlimit = [&]() {
    struct rlimit rl{};
    return getrlimit(RLIMIT_NICE, &rl) == 0 &&
           (rl.rlim_cur == RLIM_INFINITY || 20 - static_cast<long>(rl.rlim_cur) <= host_base_nice);
  }();

  // Prepare main thread using REAL kernel/signals.cpp thread_prepare().
  ThreadHost* self_th = thread_prepare();
  __atomic_store_n(&self_th->thread_port_key, kSelfKey, __ATOMIC_RELEASE);
  __atomic_store_n(&self_th->thread_port, kSelfPort, __ATOMIC_RELEASE);

  // Spawn a real peer thread backed by REAL kernel/signals.cpp thread_prepare().
  PeerState peer_st{kPeerPort, kPeerKey};
  pthread_t peer_thr{};
  check(pthread_create(&peer_thr, nullptr, peer_thread_main, &peer_st) == 0, "spawn real peer thread");
  while (!peer_st.th.load(std::memory_order_acquire)) sched_yield();
  ThreadHost* peer_th = peer_st.th.load(std::memory_order_acquire);

  // 1. getpriority / setpriority (THREAD QoS removal -2, PROCESS/ROLE cred checks on get+set,
  //    PROC_FLAG_APPLICATION ENOTSUP, cross-process host nice refresh, fork/spawn/exec lifecycle).
  {
    auto r = call_getprio(3 /*PRIO_DARWIN_THREAD*/, 0);
    check(r.err == 0 && r.v0 == 0, "PRIO_DARWIN_THREAD starts 0");
    check(call_getprio(3, 100).err == darwin::EINVAL_, "getpriority(PRIO_DARWIN_THREAD, who!=0) -> EINVAL");
    check(call_setprio(3, 100, 0x1000).err == darwin::EINVAL_, "setpriority(PRIO_DARWIN_THREAD, who!=0) -> EINVAL");
    check(call_setprio(3, 0, 0x1234).err == darwin::EINVAL_, "setpriority(PRIO_DARWIN_THREAD, bad prio) -> EINVAL");
    check(call_getprio(4, 0xffffffffu).err == darwin::EINVAL_, "getpriority(who=(id_t)-1) -> EINVAL");
    check(call_setprio(4, 0xffffffffu, 0x1000).err == darwin::EINVAL_, "setpriority(who=(id_t)-1) -> EINVAL");

    // Item 4: PRIO_DARWIN_THREAD without QoS returns 0; with QoS strips QoS and returns -2 (non-error).
    auto bg_no_qos = call_setprio(3, 0, 0x1000 /*PRIO_DARWIN_BG*/);
    check(bg_no_qos.err == 0 && bg_no_qos.v0 == 0,
          "setpriority(PRIO_DARWIN_THREAD, BG) without QoS returns 0");
    r = call_getprio(3, 0);
    check(r.err == 0 && r.v0 == 1, "getpriority(PRIO_DARWIN_THREAD) reports 1");
    check(threads::effective_nice_delta(self_th->policy, proc::bg_clamp_self()) == 6,
          "thread BG maps to nice +6");
    auto clr_no_qos = call_setprio(3, 0, 0);
    check(clr_no_qos.err == 0 && clr_no_qos.v0 == 0, "clear PRIO_DARWIN_THREAD BG without QoS returns 0");
    check(call_getprio(3, 0).v0 == 0, "getpriority(PRIO_DARWIN_THREAD) reports 0 after clear");

    // With QoS active: BG on strips QoS and returns -2; BG off while QoS active also strips QoS -> -2.
    threads::qos_nice_apply(2 /*BACKGROUND*/, -3);
    auto bg_with_qos = call_setprio(3, 0, 0x1000);
    check(bg_with_qos.err == 0 && bg_with_qos.v0 == kQosRemovedRet &&
              self_th->policy.base_qos == 0 && self_th->policy.qos_relpri == 0 &&
              self_th->policy.thread_bg_int == 1,
          "setpriority(PRIO_DARWIN_THREAD, BG) strips QoS and returns non-error -2");
    check(call_setprio(3, 0, 0).v0 == 0, "clearing BG after QoS already stripped returns 0");
    threads::qos_nice_apply(2 /*BACKGROUND*/, -5);
    auto clr_with_qos = call_setprio(3, 0, 0);
    check(clr_with_qos.err == 0 && clr_with_qos.v0 == kQosRemovedRet &&
              self_th->policy.base_qos == 0 && self_th->policy.qos_relpri == 0 &&
              threads::effective_nice_delta(self_th->policy, false) == 0,
          "setpriority(PRIO_DARWIN_THREAD, 0) strips QoS, refreshes nice to 0, returns -2");

    check(call_setprio(4 /*PRIO_DARWIN_PROCESS*/, 0, 0x1000).err == 0, "setpriority(PRIO_DARWIN_PROCESS, 0, BG)");
    r = call_getprio(4, 0);
    check(r.err == 0 && r.v0 == 1 && proc::bg_clamp_self(), "PRIO_DARWIN_PROCESS self BG stored");
    check(call_getprio(4, 100).v0 == 1, "PRIO_DARWIN_PROCESS self_pid matches who=0");
    check(call_setprio(4, 0, 0x1001 /*PRIO_DARWIN_NONUI*/).err == 0, "PRIO_DARWIN_NONUI accepted");
    check(call_setprio(4, 99999, 0x1001).err == darwin::ESRCH_, "PRIO_DARWIN_NONUI unknown pid -> ESRCH");
    check(call_setprio(4, 0, 0x2000).err == darwin::EINVAL_, "PRIO_DARWIN_PROCESS invalid prio -> EINVAL");
    check(call_getprio(4, 99999).err == darwin::ESRCH_, "getpriority(PRIO_DARWIN_PROCESS, unknown) -> ESRCH");
    check(call_setprio(4, 99999, 0x1000).err == darwin::ESRCH_, "setpriority(PRIO_DARWIN_PROCESS, unknown) -> ESRCH");
    check(call_setprio(4, 0, 0).err == 0 && call_getprio(4, 0).v0 == 0 && !proc::bg_clamp_self(),
          "PRIO_DARWIN_PROCESS self clear restores 0");

    // PRIO_DARWIN_GPU (5): get accepts who=0, set rejects who=0 with EINVAL.
    check(call_getprio(5, 0).err == 0 && call_getprio(5, 100).err == 0 &&
              call_setprio(5, 100, 1).err == 0,
          "PRIO_DARWIN_GPU get(0/self) and set(self) succeed");
    check(call_setprio(5, 0, 0).err == darwin::EINVAL_,
          "setpriority(PRIO_DARWIN_GPU, 0, ...) -> EINVAL");
    check(call_getprio(5, 99999).err == darwin::ESRCH_ && call_setprio(5, 99999, 0).err == darwin::ESRCH_,
          "PRIO_DARWIN_GPU unknown pid -> ESRCH");
    for (int w : {7, 8}) {
      check(call_getprio(w, 0).err == 0 && call_setprio(w, 0, 0).err == 0 &&
                call_getprio(w, 100).err == 0 && call_setprio(w, 100, 1).err == 0,
            "PRIO_DARWIN_GAME_MODE/CARPLAY_MODE succeed for self");
      check(call_getprio(w, 99999).err == darwin::ESRCH_ && call_setprio(w, 99999, 0).err == darwin::ESRCH_,
            "PRIO_DARWIN_GAME_MODE/CARPLAY_MODE unknown pid -> ESRCH");
    }

    // Item 11: PRIO_DARWIN_ROLE set returns ENOTSUP for non-application processes (apptype 0 or daemon),
    // while get still returns 0; APP_DEFAULT / APP_NONUI permit PRIO_DARWIN_ROLE.
    check(call_getprio(6 /*PRIO_DARWIN_ROLE*/, 0).err == 0 && call_getprio(6, 0).v0 == 0,
          "getpriority(PRIO_DARWIN_ROLE) succeeds for non-app process");
    check(call_setprio(6, 0, 1).err == darwin::ENOTSUP_ &&
              call_setprio(6, 0, 99).err == darwin::ENOTSUP_,
          "setpriority(PRIO_DARWIN_ROLE) returns ENOTSUP for apptype=0 before role range check");
    proc::apply_spawn_bg_on_exec(true, proc::kSpawnProcTypeDaemonStandard, 0);
    check(call_setprio(6, 0, 1).err == darwin::ENOTSUP_,
          "setpriority(PRIO_DARWIN_ROLE) returns ENOTSUP for DAEMON_STANDARD");
    proc::apply_spawn_bg_on_exec(true, proc::kSpawnProcTypeAppNonUi, 0);
    check(call_setprio(6, 0, 3).err == 0 && call_getprio(6, 0).v0 == 3,
          "setpriority(PRIO_DARWIN_ROLE) succeeds for APP_NONUI");
    proc::apply_spawn_bg_on_exec(true, proc::kSpawnProcTypeAppDefault, 0);

    for (int32_t role = 0; role <= 7; ++role) {
      check(call_setprio(6 /*PRIO_DARWIN_ROLE*/, 0, role).err == 0 &&
                call_getprio(6, 0).v0 == static_cast<uint64_t>(role),
            "PRIO_DARWIN_ROLE round-trip");
      const bool expect_bg = (role == 6);
      check(proc::bg_clamp_self() == expect_bg, "PRIO_DARWIN_ROLE_DARWIN_BG toggles proc bg clamp");
    }
    check(call_setprio(6, 0, -1).err == darwin::EINVAL_, "PRIO_DARWIN_ROLE -1 -> EINVAL");
    check(call_setprio(6, 0, 8).err == darwin::EINVAL_, "PRIO_DARWIN_ROLE 8 -> EINVAL");
    check(call_getprio(6, 99999).err == darwin::ESRCH_, "getpriority(PRIO_DARWIN_ROLE, unknown) -> ESRCH");
    check(call_setprio(6, 99999, 1).err == darwin::ESRCH_, "setpriority(PRIO_DARWIN_ROLE, unknown) -> ESRCH");
    check(call_getprio(99, 0).err == darwin::EINVAL_ && call_setprio(99, 0, 0).err == darwin::EINVAL_,
          "unknown priority which -> EINVAL");
    check(call_getprio(0, 0).err == 0 && call_setprio(0, 0, 0).err == 0, "POSIX PRIO_PROCESS accepted");

    // Real proc::fork(): bg_clamp (kBgProcessSelf/Ext/Spawn) + apptype are inherited; darwin_role is NOT.
    // Item 10: unprivileged cross-process GETTERS for PRIO_DARWIN_PROCESS and PRIO_DARWIN_ROLE -> EPERM.
    check(call_setprio(4, 0, 0x1000).err == 0 && call_setprio(6, 0, 6).err == 0 &&
              call_setprio(3, 0, 0x1000).err == 0 &&
              call_ctl(0x040, kSelfPort, pp_qos(6), 0xF03).err == 0,
          "set proc BG + role + thread BG + override before proc::fork");
    int ready_pipe[2] = {-1, -1}, hold_pipe[2] = {-1, -1};
    check(pipe(ready_pipe) == 0 && pipe(hold_pipe) == 0, "pipes for fork child synchronization");
    fflush(stdout);
    trap::Sys fr = proc::fork();
    if (fr.err == 0 && fr.v1 == 1) {
      close(ready_pipe[0]);
      close(hold_pipe[1]);
      bool ok = proc::self_pid() != 100 && proc::bg_clamp_self() &&
                call_getprio(4, 0).v0 == 1 && call_getprio(6, 0).v0 == 0 &&
                !threads::qos_nice_is_background() && self_th->policy.base_qos == 0 &&
                threads::effective_nice_delta(self_th->policy, proc::bg_clamp_self()) == 6;
      char c = 'R';
      (void)write(ready_pipe[1], &c, 1);
      close(ready_pipe[1]);
      (void)read(hold_pipe[0], &c, 1);
      close(hold_pipe[0]);
      ok = ok && call_getprio(6, 0).v0 == 2;
      _exit(ok ? 0 : 1);
    }
    check(fr.err == 0, "proc::fork succeeded");
    close(ready_pipe[1]);
    close(hold_pipe[0]);
    char rc = 0;
    check(read(ready_pipe[0], &rc, 1) == 1 && rc == 'R', "fork child verified initial inherited state");
    close(ready_pipe[0]);
    const uint32_t child_gpid = static_cast<uint32_t>(fr.v0);
    const pid_t child_hpid = proc::host_pid_of(static_cast<int32_t>(child_gpid));
    check(child_gpid != 100 && child_hpid > 0, "proc::fork allocated distinct child Proc slot");
    check(call_setprio(4, child_gpid, 0x1000).err == 0 && call_getprio(4, child_gpid).v0 == 0,
          "root cross-process PRIO_DARWIN_PROCESS BG succeeds and foreign get reads caller ext bit (0)");
    check(call_setprio(4, child_gpid, 0x1001).err == 0,
          "root cross-process PRIO_DARWIN_NONUI succeeds");
    check(call_setprio(6, child_gpid, 2).err == 0 && call_getprio(6, child_gpid).v0 == 2,
          "root cross-process PRIO_DARWIN_ROLE succeeds on inherited APP_DEFAULT child");
    check(call_setprio(5, child_gpid, 1).err == 0 && call_setprio(7, child_gpid, 1).err == 0,
          "cross-process PRIO_DARWIN_GPU/GAME_MODE succeeds on live child");
    check(proc::assume_identity(501, 501) == 0, "assume mobile identity uid 501");
    check(call_getprio(4, child_gpid).err == darwin::EPERM_ &&
              call_getprio(6, child_gpid).err == darwin::EPERM_,
          "unprivileged cross-process getpriority(PROCESS/ROLE) -> EPERM");
    check(call_setprio(4, child_gpid, 0).err == darwin::EPERM_ &&
              call_setprio(4, child_gpid, 0x1001).err == darwin::EPERM_ &&
              call_setprio(6, child_gpid, 1).err == darwin::EPERM_,
          "unprivileged cross-process setpriority(PROCESS/NONUI/ROLE) -> EPERM");
    // XNU bsd/kern/kern_resource.c compares calling thread cred against target proc cred even
    // for self (who == 0 or who == self_pid), so assumed uid 501 on root proc gets EPERM.
    for (uint32_t self_who : {0u, 100u}) {
      check(call_getprio(4, self_who).err == darwin::EPERM_ &&
                call_getprio(6, self_who).err == darwin::EPERM_ &&
                call_setprio(4, self_who, 0x1000).err == darwin::EPERM_ &&
                call_setprio(4, self_who, 0).err == darwin::EPERM_ &&
                call_setprio(4, self_who, 0x1001).err == darwin::EPERM_ &&
                call_setprio(6, self_who, 1).err == darwin::EPERM_,
            "assumed non-root thread gets EPERM on self PRIO_DARWIN_PROCESS/NONUI/ROLE");
    }
    check(proc::assume_identity(proc::kAuthIdNone, proc::kAuthIdNone) == 0, "restore root identity");
    check(proc::assume_identity(0, 501) == 0, "assume root uid 0 identity");
    check(call_getprio(4, 0).err == 0 && call_getprio(6, 0).err == 0 &&
              call_setprio(4, 0, 0x1001).err == 0 && call_setprio(6, 0, 1).err == 0,
          "assumed root uid 0 thread still permitted on root self");
    check(proc::assume_identity(proc::kAuthIdNone, proc::kAuthIdNone) == 0, "restore process identity");
    close(hold_pipe[1]);
    int st = 0;
    check(waitpid(child_hpid, &st, 0) == child_hpid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "proc::fork child inherited bg_clamp/apptype, did not inherit role, and observed role update");

    // Cross-process getpriority(PRIO_DARWIN_PROCESS, foreign_pid) external-bit parity
    // (XNU bsd/kern/kern_resource.c:1206-1208): validates target lookup + creds, then reads
    // current_task()'s external BG bit rather than target_task's.
    check(call_setprio(4, 0, 0).err == 0 && call_setprio(6, 0, 0).err == 0 &&
              call_setprio(3, 0, 0).err == 0,
          "clear BG state before cross-process external-bit and NiceTable tests");
    {
      int ext_go[2] = {-1, -1}, ext_done[2] = {-1, -1};
      check(pipe(ext_go) == 0 && pipe(ext_done) == 0, "pipes for external-bit readback test");
      fflush(stdout);
      trap::Sys fr_ext = proc::fork();
      if (fr_ext.err == 0 && fr_ext.v1 == 1) {
        close(ext_go[1]);
        close(ext_done[0]);
        char c = 0;
        (void)read(ext_go[0], &c, 1);
        close(ext_go[0]);
        // Child has kBgProcessExt==1, kBgProcessSelf==0; parent (pid 100) has both == 0.
        bool ok = call_getprio(4, 0).err == 0 && call_getprio(4, 0).v0 == 0 &&
                  call_getprio(4, 100).err == 0 && call_getprio(4, 100).v0 == 1 &&
                  call_getprio(4, 99999).err == darwin::ESRCH_;
        // Assumed non-root uid 501 still gets EPERM against root parent (pid 100).
        ok = ok && proc::assume_identity(501, 501) == 0 &&
             call_getprio(4, 100).err == darwin::EPERM_ &&
             proc::assume_identity(proc::kAuthIdNone, proc::kAuthIdNone) == 0;
        c = ok ? 'P' : 'F';
        (void)write(ext_done[1], &c, 1);
        close(ext_done[1]);
        _exit(ok ? 0 : 1);
      }
      check(fr_ext.err == 0, "fork child for external-bit readback test");
      close(ext_go[0]);
      close(ext_done[1]);
      const uint32_t ext_gpid = static_cast<uint32_t>(fr_ext.v0);
      const pid_t ext_hpid = proc::host_pid_of(static_cast<int32_t>(ext_gpid));
      check(call_setprio(4, ext_gpid, 0x1000).err == 0 &&
                call_getprio(4, ext_gpid).err == 0 && call_getprio(4, ext_gpid).v0 == 0,
            "parent with ext=0 calling getpriority(PROCESS, bg_child) reads 0");
      char go = 'G', res = 0;
      (void)write(ext_go[1], &go, 1);
      close(ext_go[1]);
      check(read(ext_done[0], &res, 1) == 1 && res == 'P',
            "child with ext=1 calling getpriority(PROCESS, fg_parent) reads 1 (self=0, ESRCH/EPERM kept)");
      close(ext_done[0]);
      st = 0;
      check(waitpid(ext_hpid, &st, 0) == ext_hpid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
            "external-bit readback child exited cleanly");
    }

    // Signal-free cross-process NiceTable reconciliation:
    // (1) Child threads blocked in real Linux poll() are NEVER interrupted with EINTR while
    //     PRIO_DARWIN_PROCESS and PRIO_DARWIN_ROLE toggle their real host niceness.
    // (2) Rapid overlapping BG/FG transitions from concurrent threads never lose the final state.
    int tid_pipe[2] = {-1, -1}, wake_pipe[2] = {-1, -1};
    check(pipe(tid_pipe) == 0 && pipe(wake_pipe) == 0, "pipes for cross-process poll/nice test");
    fflush(stdout);
    trap::Sys fr_bg = proc::fork();
    if (fr_bg.err == 0 && fr_bg.v1 == 1) {
      close(tid_pipe[0]);
      close(wake_pipe[1]);
      ChildBgThreadArgs ui_arg{6 /*UI*/, wake_pipe[0]}, util_arg{3 /*UTILITY*/, wake_pipe[0]};
      pthread_t t_ui{}, t_util{};
      pthread_create(&t_ui, nullptr, child_bg_thread_main, &ui_arg);
      pthread_create(&t_util, nullptr, child_bg_thread_main, &util_arg);
      while (!ui_arg.ready.load(std::memory_order_acquire) ||
             !util_arg.ready.load(std::memory_order_acquire))
        sched_yield();
      int32_t tids[2] = {ui_arg.tid.load(std::memory_order_acquire),
                         util_arg.tid.load(std::memory_order_acquire)};
      (void)write(tid_pipe[1], tids, sizeof tids);
      close(tid_pipe[1]);
      pthread_join(t_ui, nullptr);
      pthread_join(t_util, nullptr);
      close(wake_pipe[0]);
      const bool poll_ok = ui_arg.poll_ret.load(std::memory_order_acquire) == 1 &&
                           util_arg.poll_ret.load(std::memory_order_acquire) == 1;
      _exit(poll_ok ? 0 : 1);
    }
    check(fr_bg.err == 0, "fork child for cross-process poll/niceness test");
    close(tid_pipe[1]);
    close(wake_pipe[0]);
    int32_t child_tids[2] = {0, 0};
    check(read(tid_pipe[0], child_tids, sizeof child_tids) == static_cast<ssize_t>(sizeof child_tids) &&
              child_tids[0] > 0 && child_tids[1] > 0,
          "received existing child worker tids");
    close(tid_pipe[0]);
    const uint32_t bg_gpid = static_cast<uint32_t>(fr_bg.v0);
    const pid_t bg_hpid = proc::host_pid_of(static_cast<int32_t>(bg_gpid));
    {
      // Give child workers time to enter blocking poll() before toggling background/role state.
      struct timespec ts{0, 20 * 1000 * 1000};
      nanosleep(&ts, nullptr);
    }
    if (have_nice_rlimit) {
      check(wait_for_host_nice(child_tids[0], host_base_nice + 0) &&
                wait_for_host_nice(child_tids[1], host_base_nice + 2),
            "existing child threads start at UI (+0) and UTILITY (+2) host nice");
      check(call_setprio(4 /*PRIO_DARWIN_PROCESS*/, bg_gpid, 0x1000).err == 0 &&
                getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[0])) == host_base_nice + 6 &&
                getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[1])) == host_base_nice + 6,
            "cross-process PRIO_DARWIN_PROCESS BG clamps poll()-blocked child threads to +6");
      check(call_setprio(4 /*PRIO_DARWIN_PROCESS*/, bg_gpid, 0).err == 0 &&
                getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[0])) == host_base_nice + 0 &&
                getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[1])) == host_base_nice + 2,
            "cross-process PRIO_DARWIN_PROCESS un-BG restores UI (+0) and UTILITY (+2)");
      check(call_setprio(6 /*PRIO_DARWIN_ROLE*/, bg_gpid, 6 /*DARWIN_BG*/).err == 0 &&
                getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[0])) == host_base_nice + 6 &&
                getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[1])) == host_base_nice + 6,
            "cross-process PRIO_DARWIN_ROLE_DARWIN_BG clamps poll()-blocked child threads to +6");
      check(call_setprio(6 /*PRIO_DARWIN_ROLE*/, bg_gpid, 1 /*UI_FOCAL*/).err == 0 &&
                getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[0])) == host_base_nice + 0 &&
                getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[1])) == host_base_nice + 2,
            "cross-process PRIO_DARWIN_ROLE un-BG restores UI (+0) and UTILITY (+2)");

      // Rapid overlapping BG/FG transitions from two concurrent setter threads without waiting.
      std::atomic<bool> go{false};
      OverlapHammerArgs h_proc{bg_gpid, false, &go}, h_role{bg_gpid, true, &go};
      pthread_t th_proc{}, th_role{};
      check(pthread_create(&th_proc, nullptr, overlap_hammer_main, &h_proc) == 0 &&
                pthread_create(&th_role, nullptr, overlap_hammer_main, &h_role) == 0,
            "spawn concurrent BG/FG setter threads");
      go.store(true, std::memory_order_release);
      pthread_join(th_proc, nullptr);
      pthread_join(th_role, nullptr);
      bool seq_ok = h_proc.ok.load(std::memory_order_acquire) && h_role.ok.load(std::memory_order_acquire);
      // Back-to-back BG->FG->BG->FG with no waits: final state FG must restore +0 / +2.
      for (int k = 0; k < 20; ++k) {
        seq_ok = seq_ok && call_setprio(4, bg_gpid, 0x1000).err == 0 &&
                 call_setprio(4, bg_gpid, 0).err == 0;
      }
      seq_ok = seq_ok && call_setprio(6, bg_gpid, 1).err == 0 &&
               getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[0])) == host_base_nice + 0 &&
               getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[1])) == host_base_nice + 2;
      // Back-to-back FG->BG->FG->BG with no waits: final state BG must clamp both to +6.
      for (int k = 0; k < 20; ++k) {
        seq_ok = seq_ok && call_setprio(4, bg_gpid, 0).err == 0 &&
                 call_setprio(4, bg_gpid, 0x1000).err == 0;
      }
      seq_ok = seq_ok &&
               getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[0])) == host_base_nice + 6 &&
               getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[1])) == host_base_nice + 6;
      // Final restore to FG.
      seq_ok = seq_ok && call_setprio(4, bg_gpid, 0).err == 0 &&
               getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[0])) == host_base_nice + 0 &&
               getpriority(PRIO_PROCESS, static_cast<id_t>(child_tids[1])) == host_base_nice + 2;
      check(seq_ok, "rapid overlapping BG/FG transitions preserve exact final host niceness");
    } else {
      // Even without RLIMIT_NICE, exercise transitions so poll() EINTR isolation is verified.
      check(call_setprio(4, bg_gpid, 0x1000).err == 0 && call_setprio(4, bg_gpid, 0).err == 0 &&
                call_setprio(6, bg_gpid, 6).err == 0 && call_setprio(6, bg_gpid, 1).err == 0,
            "cross-process transitions exercised while child blocks in poll()");
    }
    char wake = 'W';
    (void)write(wake_pipe[1], &wake, 1);
    close(wake_pipe[1]);
    st = 0;
    check(waitpid(bg_hpid, &st, 0) == bg_hpid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "child threads blocked in poll() were never interrupted with EINTR");

    // Immediate backgrounding after proc::fork() with live parent workers:
    // parent workers must NEVER be demoted to +6 while every child observes +6.
    {
      constexpr int kParentWorkers = 4;
      ParentWorkerArgs pw[kParentWorkers] = {{6}, {6}, {3}, {3}};
      pthread_t pth[kParentWorkers]{};
      bool spawned_ok = true;
      for (int i = 0; i < kParentWorkers; ++i)
        spawned_ok = spawned_ok && pthread_create(&pth[i], nullptr, parent_worker_main, &pw[i]) == 0;
      check(spawned_ok, "spawn live parent workers before immediate fork+background stress");
      for (int i = 0; i < kParentWorkers; ++i)
        while (!pw[i].ready.load(std::memory_order_acquire)) sched_yield();

      bool iso_ok = true;
      for (int iter = 0; iter < 16 && iso_ok; ++iter) {
        int ack_pipe[2] = {-1, -1};
        if (pipe(ack_pipe) != 0) { iso_ok = false; break; }
        fflush(stdout);
        trap::Sys fr_iso = proc::fork();
        if (fr_iso.err == 0 && fr_iso.v1 == 1) {
          close(ack_pipe[1]);
          char c = 0;
          (void)read(ack_pipe[0], &c, 1);
          close(ack_pipe[0]);
          errno = 0;
          int my_nice = getpriority(PRIO_PROCESS, 0);
          bool ok = proc::bg_clamp_self() && (!have_nice_rlimit || my_nice == host_base_nice + 6);
          _exit(ok ? 0 : 1);
        }
        close(ack_pipe[0]);
        if (fr_iso.err != 0) { close(ack_pipe[1]); iso_ok = false; break; }
        const uint32_t cgpid = static_cast<uint32_t>(fr_iso.v0);
        const pid_t chpid = proc::host_pid_of(static_cast<int32_t>(cgpid));
        // Background the child IMMEDIATELY without waiting for child startup!
        if (call_setprio(4, cgpid, 0x1000).err != 0) iso_ok = false;
        if (have_nice_rlimit) {
          for (int i = 0; i < kParentWorkers; ++i) {
            const int want = host_base_nice + (pw[i].qos == 3 ? 2 : 0);
            if (getpriority(PRIO_PROCESS, static_cast<id_t>(pw[i].tid.load(std::memory_order_acquire))) != want)
              iso_ok = false;
          }
        }
        char a = 'A';
        (void)write(ack_pipe[1], &a, 1);
        close(ack_pipe[1]);
        int wst = 0;
        if (waitpid(chpid, &wst, 0) != chpid || !WIFEXITED(wst) || WEXITSTATUS(wst) != 0) iso_ok = false;
      }
      for (int i = 0; i < kParentWorkers; ++i) pw[i].stop.store(true, std::memory_order_release);
      for (int i = 0; i < kParentWorkers; ++i) pthread_join(pth[i], nullptr);
      check(iso_ok, "immediate fork+background clamps child to +6 without demoting parent workers");
    }

    // Role-only kBgRole MUST NOT leak across fork; same-UID mobile (501) manages same-UID child.
    check(call_setprio(4, 0, 0).err == 0 && call_setprio(6, 0, 6).err == 0,
          "set role-only BG without PRIO_DARWIN_PROCESS");
    const proc::Cred saved_cred = proc::cred();
    proc::cred() = {501, 501, 501, 501, 501, 501, false};
    int rp2[2] = {-1, -1}, hp2[2] = {-1, -1};
    check(pipe(rp2) == 0 && pipe(hp2) == 0, "pipes for same-UID fork test");
    fflush(stdout);
    trap::Sys fr2 = proc::fork();
    if (fr2.err == 0 && fr2.v1 == 1) {
      close(rp2[0]);
      close(hp2[1]);
      bool ok = call_getprio(6, 0).v0 == 0 && !proc::bg_clamp_self() &&
                threads::effective_nice_delta(self_th->policy, proc::bg_clamp_self()) == 0;
      char c = 'M';
      (void)write(rp2[1], &c, 1);
      close(rp2[1]);
      (void)read(hp2[0], &c, 1);
      close(hp2[0]);
      ok = ok && call_getprio(6, 0).v0 == 3 && proc::bg_clamp_self();
      _exit(ok ? 0 : 1);
    }
    check(fr2.err == 0, "same-UID proc::fork succeeded");
    close(rp2[1]);
    close(hp2[0]);
    char rc2 = 0;
    check(read(rp2[0], &rc2, 1) == 1 && rc2 == 'M', "same-UID child did not inherit role or kBgRole");
    close(rp2[0]);
    const uint32_t mob_gpid = static_cast<uint32_t>(fr2.v0);
    const pid_t mob_hpid = proc::host_pid_of(static_cast<int32_t>(mob_gpid));
    check(call_setprio(4, mob_gpid, 0x1000).err == 0 &&
              call_getprio(4, mob_gpid).v0 == 0 &&
              call_setprio(4, mob_gpid, 0x1001).err == 0 &&
              call_setprio(6, mob_gpid, 3).err == 0 &&
              call_getprio(6, mob_gpid).v0 == 3,
          "same-UID mobile (501) can get/set PROCESS BG, NONUI, and ROLE on same-UID child");
    proc::cred() = {502, 502, 502, 502, 502, 502, false};
    check(call_getprio(4, mob_gpid).err == darwin::EPERM_ &&
              call_getprio(6, mob_gpid).err == darwin::EPERM_ &&
              call_setprio(4, mob_gpid, 0).err == darwin::EPERM_ &&
              call_setprio(4, mob_gpid, 0x1001).err == darwin::EPERM_ &&
              call_setprio(6, mob_gpid, 1).err == darwin::EPERM_,
          "different uid 502 gets EPERM on uid-501 child getters and setters");
    proc::cred() = saved_cred;
    close(hp2[1]);
    st = 0;
    check(waitpid(mob_hpid, &st, 0) == mob_hpid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "same-UID mobile child verified non-inherited role and cross-process updates");

    // Item 6: Non-SETEXEC posix_spawn inheritance + copy_in apptype parsing.
    // Explicit non-BG apptype replaces inherited kBgSpawn while preserving kBgProcessSelf/Ext.
    check(proc::inherited_bg_clamp(proc::kBgProcessSelf | proc::kBgRole, false, 0) == proc::kBgProcessSelf &&
              proc::inherited_bg_clamp(proc::kBgProcessExt | proc::kBgSpawn, false, 0) ==
                  (proc::kBgProcessExt | proc::kBgSpawn) &&
              proc::inherited_bg_clamp(proc::kBgProcessSelf | proc::kBgSpawn, true, 0) ==
                  proc::kBgProcessSelf &&
              proc::inherited_bg_clamp(proc::kBgProcessExt | proc::kBgSpawn, true, 0) ==
                  proc::kBgProcessExt &&
              proc::inherited_bg_clamp(proc::kBgProcessSelf, true, proc::kBgSpawn) ==
                  (proc::kBgProcessSelf | proc::kBgSpawn),
          "posix_spawn replaces kBgSpawn when explicit apptype is supplied and keeps kBgProcessSelf/Ext");
    uint8_t attr_buf[40] = {};
    bool has_at = false;
    uint32_t out_at = 0;
    uint8_t sbg = 0;
    uint32_t at_bg = proc::kSpawnProcTypeDaemonBackground, at_std = proc::kSpawnProcTypeDaemonStandard,
             at_zero = 0u, at_bad = 0x00000900u;
    memcpy(attr_buf + 36, &at_bg, 4);
    proc::parse_spawn_apptype(reinterpret_cast<uint64_t>(attr_buf), 40, &has_at, &out_at, &sbg);
    check(has_at && out_at == at_bg && sbg == proc::kBgSpawn,
          "parse_spawn_apptype decodes DAEMON_BACKGROUND via copy_in");
    proc::parse_spawn_apptype(reinterpret_cast<uint64_t>(attr_buf), 36, &has_at, &out_at, &sbg);
    check(!has_at && out_at == 0 && sbg == 0, "parse_spawn_apptype ignores attr_size < 40");
    memcpy(attr_buf + 36, &at_std, 4);
    proc::parse_spawn_apptype(reinterpret_cast<uint64_t>(attr_buf), 40, &has_at, &out_at, &sbg);
    check(has_at && out_at == at_std && sbg == 0,
          "parse_spawn_apptype decodes non-BG apptype with has_apptype=true");
    memcpy(attr_buf + 36, &at_zero, 4);
    proc::parse_spawn_apptype(reinterpret_cast<uint64_t>(attr_buf), 40, &has_at, &out_at, &sbg);
    check(!has_at && out_at == 0 && sbg == 0, "parse_spawn_apptype treats apptype 0 as unspecified");
    memcpy(attr_buf + 36, &at_bad, 4);
    proc::parse_spawn_apptype(reinterpret_cast<uint64_t>(attr_buf), 40, &has_at, &out_at, &sbg);
    check(!has_at && out_at == 0 && sbg == 0, "parse_spawn_apptype ignores out-of-range apptype");
    proc::parse_spawn_apptype(0xdeadbeefull, 40, &has_at, &out_at, &sbg);
    check(!has_at && out_at == 0 && sbg == 0, "parse_spawn_apptype handles copy_in fault cleanly");

    // execve and SETEXEC preserve darwin_role and bg_clamp; only thread state resets.
    check(call_setprio(4, 0, 0x1000).err == 0 && call_setprio(6, 0, 6).err == 0 &&
              call_setprio(3, 0, 0x1000).err == 0,
          "set proc BG + role + thread BG before exec");
    proc::apply_spawn_bg_on_exec(true, proc::kSpawnProcTypeDaemonBackground, proc::kBgSpawn);
    threads::qos_nice_on_exec();
    check(call_getprio(6, 0).v0 == 6 && call_getprio(4, 0).v0 == 1 && proc::bg_clamp_self() &&
              call_getprio(3, 0).v0 == 0 && self_th->policy.base_qos == 2 &&
              threads::effective_nice_delta(self_th->policy, proc::bg_clamp_self()) == 6,
          "execve preserves darwin_role and proc bg_clamp while setting primordial main QoS");
    // SETEXEC with apptype == 0 (xpcproxy) preserves existing kBgSpawn + apptype + role + proc BG.
    proc::apply_spawn_bg_on_exec(false, 0, 0);
    check(call_setprio(4, 0, 0).err == 0, "clear PRIO_DARWIN_PROCESS self bit");
    // Restore APP_DEFAULT so role can be cleared back to 0.
    proc::apply_spawn_bg_on_exec(true, proc::kSpawnProcTypeAppDefault, 0);
    check(call_setprio(6, 0, 0).err == 0, "clear darwin_role back to 0");
    // Re-set kBgSpawn, then verify SETEXEC without apptype keeps it, and non-BG apptype clears it.
    proc::apply_spawn_bg_on_exec(true, proc::kSpawnProcTypeDaemonBackground, proc::kBgSpawn);
    proc::apply_spawn_bg_on_exec(false, 0, 0);
    check(proc::bg_clamp_self() && call_getprio(4, 0).v0 == 0,
          "SETEXEC without apptype preserves kBgSpawn without setting PRIO_DARWIN_PROCESS self bit");
    proc::apply_spawn_bg_on_exec(true, proc::kSpawnProcTypeAppDefault, 0);
    check(!proc::bg_clamp_self() && call_setprio(6, 0, 2).err == 0 && call_getprio(6, 0).v0 == 2,
          "SETEXEC with APP_DEFAULT clears kBgSpawn and enables PRIO_DARWIN_ROLE");
    check(call_setprio(6, 0, 0).err == 0, "restore darwin_role to 0");
  }

  // 2. iopolicysys (XNU tier-0 -> IOPOL_DEFAULT(0), thread QoS stripping -2, iOS vs macOS, fork/exec).
  {
    threads::qos_nice_on_exec();
    // Clear base_qos first to test baseline returns of 0.
    self_th->policy.base_qos = 0;

    IoPolParam p{};
    p = {0 /*PROCESS*/, 0 /*DISK*/, -1};
    check(call_iopol(1 /*GET*/, &p).err == 0 && p.policy == 0,
          "iopolicysys disk process starts IOPOL_DEFAULT(0)");
    p = {1 /*THREAD*/, 0 /*DISK*/, -1};
    check(call_iopol(1, &p).err == 0 && p.policy == 0,
          "iopolicysys disk thread starts IOPOL_DEFAULT(0)");
    p = {2 /*DARWIN_BG*/, 0 /*DISK*/, -1};
    check(call_iopol(1, &p).err == darwin::ENOTSUP_,
          "iopolicysys disk DARWIN_BG GET returns ENOTSUP on iOS");
    p = {2, 0, 3};
    check(call_iopol(2, &p).err == darwin::ENOTSUP_,
          "iopolicysys disk DARWIN_BG SET returns ENOTSUP on iOS");

    // Non-zero upper 32 bits in x0 must be ignored (cmd is a 32-bit int).
    p = {0, 0, 3};
    check(call_iopol(0xdeadbeef00000002ull, &p).err == 0, "iopolicysys SET masks 32-bit cmd");
    IoPolParam dirty{0, 0, -1};
    check(call_iopol(0xfeedface00000001ull, &dirty).err == 0 && dirty.policy == 3,
          "iopolicysys GET masks 32-bit cmd");

    // Both PROCESS and THREAD scopes normalize IOPOL_IMPORTANT(1) -> IOPOL_DEFAULT(0).
    for (int32_t sc : {0, 1}) {
      for (int32_t pol : {0, 1, 2, 3, 4, 5}) {
        p = {sc, 0, pol};
        auto sr = call_iopol(2 /*SET*/, &p);
        check(sr.err == 0 && sr.v0 == 0, "iopolicysys set disk policy without QoS returns 0");
        IoPolParam q{sc, 0, -1};
        const int32_t expect = (pol == 1) ? 0 : pol;
        check(call_iopol(1, &q).err == 0 && q.policy == expect,
              "iopolicysys get disk policy normalizes tier 0 -> 0");
      }
    }

    // Item 5: Thread-scoped IOPOL_TYPE_DISK with QoS active:
    // DEFAULT (0) and PASSIVE (2) preserve QoS and return 0;
    // IMPORTANT (1), THROTTLE (3), UTILITY (4), STANDARD (5) strip QoS, refresh nice, and return -2.
    threads::qos_nice_apply(2 /*BACKGROUND*/, -4);
    p = {1, 0, 0 /*DEFAULT*/};
    auto rd = call_iopol(2, &p);
    check(rd.err == 0 && rd.v0 == 0 && self_th->policy.base_qos == 2,
          "iopolicysys thread DISK DEFAULT preserves QoS and returns 0");
    p = {1, 0, 2 /*PASSIVE*/};
    auto rp = call_iopol(2, &p);
    check(rp.err == 0 && rp.v0 == 0 && self_th->policy.base_qos == 2,
          "iopolicysys thread DISK PASSIVE preserves QoS and returns 0");
    for (int32_t pol : {1 /*IMPORTANT*/, 3 /*THROTTLE*/, 4 /*UTILITY*/, 5 /*STANDARD*/}) {
      threads::qos_nice_apply(2 /*BACKGROUND*/, -4);
      p = {1, 0, pol};
      auto r = call_iopol(2, &p);
      IoPolParam chk{1, 0, -1};
      const int32_t expect = (pol == 1) ? 0 : pol;
      check(r.err == 0 && r.v0 == kQosRemovedRet && self_th->policy.base_qos == 0 &&
                self_th->policy.qos_relpri == 0 &&
                threads::effective_nice_delta(self_th->policy, false) == 0 &&
                call_iopol(1, &chk).err == 0 && chk.policy == expect,
            "iopolicysys thread DISK strips QoS, refreshes nice, normalizes tier 0, returns -2");
    }

    // Process scope SET never strips thread QoS.
    threads::qos_nice_apply(3 /*UTILITY*/, 0);
    p = {0, 0, 5};
    auto proc_set = call_iopol(2, &p);
    check(proc_set.err == 0 && proc_set.v0 == 0 && self_th->policy.base_qos == 3,
          "iopolicysys process scope SET preserves thread QoS");
    self_th->policy.base_qos = 0;

    // Thread scope stays independent of process scope.
    p = {1, 0, 3 /*THROTTLE*/};
    check(call_iopol(2, &p).err == 0, "iopolicysys set thread THROTTLE");
    IoPolParam gp{0, 0, -1}, gt{1, 0, -1};
    check(call_iopol(1, &gp).err == 0 && gp.policy == 5 &&
              call_iopol(1, &gt).err == 0 && gt.policy == 3,
          "iopolicysys thread and process scopes independent");

    // macOS DARWIN_BG scope starts 0, accepts DEFAULT(0->UTILITY)/THROTTLE(3)/UTILITY(4), rejects 1/2/5.
    g_test_mac = true;
    IoPolParam gb{2, 0, -1};
    check(call_iopol(1, &gb).err == 0 && gb.policy == 0,
          "macOS iopolicysys DARWIN_BG starts IOPOL_DEFAULT(0)");
    p = {2, 0, 3};
    check(call_iopol(2, &p).err == 0, "macOS iopolicysys DARWIN_BG accepts THROTTLE");
    gb = {2, 0, -1};
    check(call_iopol(1, &gb).err == 0 && gb.policy == 3, "macOS iopolicysys DARWIN_BG returns THROTTLE");
    p = {2, 0, 0};
    check(call_iopol(2, &p).err == 0, "macOS iopolicysys DARWIN_BG accepts DEFAULT");
    gb = {2, 0, -1};
    check(call_iopol(1, &gb).err == 0 && gb.policy == 4,
          "macOS iopolicysys DARWIN_BG SET(DEFAULT) stores UTILITY(4)");
    p = {2, 0, 1};
    check(call_iopol(2, &p).err == darwin::EINVAL_, "macOS iopolicysys DARWIN_BG rejects IMPORTANT");
    p = {2, 0, 5};
    check(call_iopol(2, &p).err == darwin::EINVAL_, "macOS iopolicysys DARWIN_BG rejects STANDARD");
    g_test_mac = false;

    p = {0, 0, 6};
    check(call_iopol(2, &p).err == darwin::EINVAL_, "iopolicysys rejects disk policy 6");
    p = {0, 0, -1};
    check(call_iopol(2, &p).err == darwin::EINVAL_, "iopolicysys rejects disk policy -1");
    p = {3, 0, 0};
    check(call_iopol(2, &p).err == darwin::EINVAL_, "iopolicysys rejects scope 3");
    p = {0, 32, 0};
    check(call_iopol(2, &p).err == darwin::EINVAL_, "iopolicysys rejects type 32");
    p = {0, 0, 0};
    check(call_iopol(9, &p).err == darwin::EINVAL_, "iopolicysys rejects invalid cmd");
    uint64_t bad_null[2] = {1, 0};
    uint64_t bad_ptr[2] = {1, 0xdeadbeefull};
    check(trap::bsd_iopolicysys(bad_null).err == darwin::EFAULT_, "iopolicysys null arg -> EFAULT");
    check(trap::bsd_iopolicysys(bad_ptr).err == darwin::EFAULT_, "iopolicysys bad arg -> EFAULT");

    trap::iopol_reset_thread_after_fork();
    gp = {0, 0, -1};
    gt = {1, 0, -1};
    check(call_iopol(1, &gp).err == 0 && gp.policy == 5 &&
              call_iopol(1, &gt).err == 0 && gt.policy == 0,
          "iopol_reset_thread_after_fork resets thread only");
    p = {1, 0, 2 /*PASSIVE*/};
    check(call_iopol(2, &p).err == 0, "set thread PASSIVE before exec");
    trap::iopol_reset_on_exec();
    gp = {0, 0, -1};
    gt = {1, 0, -1};
    check(call_iopol(1, &gp).err == 0 && gp.policy == 5 &&
              call_iopol(1, &gt).err == 0 && gt.policy == 0,
          "iopol_reset_on_exec resets thread scope and preserves process scope");
    p = {0, 0, 0};
    check(call_iopol(2, &p).err == 0, "reset process disk policy back to default");
  }

  // 3. MIG thread_policy_set / thread_policy_get (real mig::parse + mig::serve + threads.cpp + signals.cpp).
  {
    auto ex0 = mig_policy_get(kSelfPort, mig::Kobj::kThread, 1, 1, 0);
    check(ex0.ret == 0 && ex0.count == 1 && ex0.words[0] == 1 && ex0.is_default == 0,
          "EXTENDED_POLICY default: timeshare=1, is_default=0");
    auto tc0 = mig_policy_get(kSelfPort, mig::Kobj::kThread, 2, 4, 0);
    check(tc0.ret == 0 && tc0.count == 4 && tc0.is_default == 1 &&
              tc0.words[0] == 0 && tc0.words[1] == 120000 && tc0.words[2] == 240000 && tc0.words[3] == 1,
          "TIME_CONSTRAINT_POLICY default: is_default=1");

    uint32_t ts_off = 0;
    uint32_t imp = static_cast<uint32_t>(-7);
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 1, &ts_off, 1) == 0, "set EXTENDED timeshare=0");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 3, &imp, 1) == 0, "set PRECEDENCE importance=-7");
    auto ex1 = mig_policy_get(kSelfPort, mig::Kobj::kThread, 1, 1, 0);
    check(ex1.ret == 0 && ex1.words[0] == 0 && ex1.is_default == 0, "get EXTENDED returns timeshare=0");
    auto ex_def = mig_policy_get(kSelfPort, mig::Kobj::kThread, 1, 1, 1);
    check(ex_def.ret == 0 && ex_def.words[0] == 1 && ex_def.is_default == 1, "get EXTENDED default returns 1");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 1, nullptr, 0) == 0, "set STANDARD_POLICY (count 0)");
    auto ex2 = mig_policy_get(kSelfPort, mig::Kobj::kThread, 1, 1, 0);
    auto pr_after_std = mig_policy_get(kSelfPort, mig::Kobj::kThread, 3, 1, 0);
    check(ex2.ret == 0 && ex2.words[0] == 1 && ex2.is_default == 0 &&
              pr_after_std.ret == 0 && static_cast<int32_t>(pr_after_std.words[0]) == -7,
          "STANDARD_POLICY restores timeshare=1 and leaves importance intact");
    auto std_get = mig_policy_get(kSelfPort, mig::Kobj::kThread, 1, 0, 0);
    check(std_get.ret == 0 && std_get.count == 0 && std_get.is_default == 0, "STANDARD_POLICY get count=0");

    uint32_t rt_in[4] = {400000, 20000, 200000, 0};
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 2, rt_in, 4) == 0, "set TIME_CONSTRAINT_POLICY");
    auto tc1 = mig_policy_get(kSelfPort, mig::Kobj::kThread, 2, 4, 0);
    check(tc1.ret == 0 && tc1.count == 4 && tc1.is_default == 0 &&
              tc1.words[0] == 400000 && tc1.words[1] == 100000 && tc1.words[2] == 200000 && tc1.words[3] == 0,
          "get TIME_CONSTRAINT_POLICY returns normalized params with is_default=0");
    auto ex_rt = mig_policy_get(kSelfPort, mig::Kobj::kThread, 1, 1, 0);
    check(ex_rt.ret == 0 && ex_rt.words[0] == 1 && ex_rt.is_default == 1,
          "RT thread EXTENDED_POLICY reports timeshare=1, is_default=1");
    check(threads::effective_nice_delta(self_th->policy, false) == 0,
          "RT thread nice delta stays 0 (no negative boost)");

    uint32_t rtp_ok[5] = {240000, 120000, 200000, 1, 97};
    uint32_t rtp_hi[5] = {240000, 120000, 200000, 1, 110};
    uint32_t rtp_lo[5] = {240000, 120000, 200000, 1, 96};
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 10, rtp_ok, 5) == 0,
          "set TIME_CONSTRAINT_WITH_PRIORITY_POLICY priority=97");
    auto tc10 = mig_policy_get(kSelfPort, mig::Kobj::kThread, 10, 5, 0);
    check(tc10.ret == 0 && tc10.count == 5 && tc10.is_default == 0 && tc10.words[4] == 97,
          "get TIME_CONSTRAINT_WITH_PRIORITY_POLICY returns priority 97");
    uint32_t bad_rt_comp[4] = {240000, 100, 200000, 1};
    uint32_t bad_rt_ord[4] = {240000, 200000, 100000, 1};
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 2, bad_rt_comp, 4) == 4, "reject RT comp < 50us");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 2, bad_rt_ord, 4) == 4, "reject RT constraint < comp");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 10, rtp_hi, 5) == 4, "reject RT prio != 97 (110)");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 10, rtp_lo, 5) == 4, "reject RT prio != 97 (96)");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 10, rtp_ok, 4) == 4, "reject RT prio count < 5");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 1, nullptr, 0) == 0, "STANDARD_POLICY exits RT mode");
    auto tc_after = mig_policy_get(kSelfPort, mig::Kobj::kThread, 2, 4, 0);
    check(tc_after.ret == 0 && tc_after.is_default == 1, "TIME_CONSTRAINT back to default after STANDARD");

    uint32_t peer_imp = 11;
    check(mig_policy_set(kPeerPort, mig::Kobj::kThread, 3, &peer_imp, 1) == 0, "set peer PRECEDENCE=11");
    auto pr_self = mig_policy_get(kSelfPort, mig::Kobj::kThread, 3, 1, 0);
    auto pr_peer = mig_policy_get(kPeerPort, mig::Kobj::kThread, 3, 1, 0);
    check(pr_self.ret == 0 && static_cast<int32_t>(pr_self.words[0]) == -7 &&
              pr_peer.ret == 0 && static_cast<int32_t>(pr_peer.words[0]) == 11,
          "PRECEDENCE stored per thread without cross-talk");
    auto pr_def = mig_policy_get(kSelfPort, mig::Kobj::kThread, 3, 1, 1);
    check(pr_def.ret == 0 && pr_def.words[0] == 0 && pr_def.is_default == 1, "get PRECEDENCE default returns 0");

    uint32_t tag = 42;
    check(mig_policy_set(kPeerPort, mig::Kobj::kThread, 4, &tag, 1) == 46,
          "THREAD_AFFINITY_POLICY set -> KERN_NOT_SUPPORTED(46)");
    check(mig_policy_get(kPeerPort, mig::Kobj::kThread, 4, 1, 0).ret == 46,
          "THREAD_AFFINITY_POLICY get -> KERN_NOT_SUPPORTED(46)");
    check(mig_policy_set(kDeadPort, mig::Kobj::kThread, 4, &tag, 1) == 4 &&
              mig_policy_get(kDeadPort, mig::Kobj::kThread, 4, 1, 0).ret == 4,
          "THREAD_AFFINITY_POLICY dead port -> KERN_INVALID_ARGUMENT(4)");

    // Stale port-name reuse (kobject_key mismatch) must NOT alias peer_th.
    g_peer_key_override.store(0x8888ull, std::memory_order_release);
    uint32_t stale_imp = 99;
    check(mig_policy_set(kPeerPort, mig::Kobj::kThread, 3, &stale_imp, 1) == 4,
          "stale port key mismatch rejected in policy_set");
    check(mig_policy_get(kPeerPort, mig::Kobj::kThread, 3, 1, 0).ret == 4,
          "stale port key mismatch rejected in policy_get");
    check(call_ctl(0x040, kPeerPort, pp_qos(6), 0x555).err == darwin::ESRCH_,
          "stale port key mismatch rejected in bsdthread_ctl");
    g_peer_key_override.store(kPeerKey, std::memory_order_release);
    check(mig_policy_get(kPeerPort, mig::Kobj::kThread, 3, 1, 0).words[0] == 11,
          "peer thread untouched after stale-key attempt");

    // Remote-task kThread port (known_kthread=true, kobject_key=0).
    uint32_t bg_on = 0x1000, bg_off = 0;
    check(mig_policy_set(kRemotePort, mig::Kobj::kThread, 5, &bg_on, 1) == 2,
          "remote kThread BACKGROUND_POLICY set -> KERN_PROTECTION_FAILURE(2)");
    check(mig_policy_set(kRemotePort, mig::Kobj::kThread, 4, &tag, 1) == 46 &&
              mig_policy_get(kRemotePort, mig::Kobj::kThread, 4, 1, 0).ret == 46,
          "remote kThread AFFINITY -> KERN_NOT_SUPPORTED(46)");
    check(mig_policy_set(kRemotePort, mig::Kobj::kThread, 3, &imp, 1) == 0,
          "remote kThread PRECEDENCE set accepted without aliasing local thread");
    auto rem_ex = mig_policy_get(kRemotePort, mig::Kobj::kThread, 1, 1, 0);
    auto rem_ex_def = mig_policy_get(kRemotePort, mig::Kobj::kThread, 1, 1, 1);
    auto rem_tc = mig_policy_get(kRemotePort, mig::Kobj::kThread, 2, 4, 0);
    check(rem_ex.ret == 0 && rem_ex.words[0] == 1 && rem_ex.is_default == 0 &&
              rem_ex_def.ret == 0 && rem_ex_def.is_default == 1,
          "remote kThread EXTENDED_POLICY preserves is_default=0 unless requested");
    check(rem_tc.ret == 0 && rem_tc.is_default == 1 && rem_tc.words[1] == 120000,
          "remote kThread TIME_CONSTRAINT get returns defaults with is_default=1");
    check(call_ctl(0x040, kRemotePort, pp_qos(6), 0x555).err == darwin::ESRCH_,
          "remote kThread port rejected in bsdthread_ctl");
    const uint64_t saved_peer_tk = __atomic_load_n(&peer_th->thread_port_key, __ATOMIC_ACQUIRE);
    __atomic_store_n(&peer_th->thread_port_key, 0ull, __ATOMIC_RELEASE);
    g_peer_key_override.store(0ull, std::memory_order_release);
    check(!thread_with_port(kPeerPort, 0, [](ThreadHost*, void*) {}, nullptr) &&
              call_ctl(0x040, kPeerPort, pp_qos(6), 0x777).err == darwin::ESRCH_,
          "port!=0 with key==0 never aliases a local thread with thread_port_key==0");
    __atomic_store_n(&peer_th->thread_port_key, saved_peer_tk, __ATOMIC_RELEASE);
    g_peer_key_override.store(kPeerKey, std::memory_order_release);

    // Item 7: Separate internal vs external THREAD_BACKGROUND_POLICY bits.
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 5, &bg_on, 1) == 0, "set self THREAD_BACKGROUND_POLICY on");
    auto bg_get = mig_policy_get(kSelfPort, mig::Kobj::kThread, 5, 1, 0);
    check(bg_get.ret == 0 && bg_get.words[0] == 0x1000 && call_getprio(3, 0).v0 == 1 &&
              self_th->policy.thread_bg_int == 1 && self_th->policy.thread_bg_ext == 0,
          "self THREAD_BACKGROUND_POLICY sets thread_bg_int and syncs with PRIO_DARWIN_THREAD");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 5, &bg_off, 1) == 0, "clear self THREAD_BACKGROUND_POLICY");

    // External BG set on peer_th: sets thread_bg_ext only, clamps peer nice to +6, does NOT appear
    // in peer's own getpriority(PRIO_DARWIN_THREAD), and survives peer's internal BG clear.
    check(mig_policy_set(kPeerPort, mig::Kobj::kThread, 5, &bg_on, 1) == 0 &&
              peer_th->policy.thread_bg_ext == 1 && peer_th->policy.thread_bg_int == 0 &&
              threads::effective_nice_delta(peer_th->policy, false) == 6 &&
              mig_policy_get(kPeerPort, mig::Kobj::kThread, 5, 1, 0).words[0] == 0x1000,
          "external THREAD_BACKGROUND_POLICY sets thread_bg_ext without touching thread_bg_int");
    const int prev_seq = peer_st.cmd_seq.load(std::memory_order_acquire);
    peer_st.cmd.store(1, std::memory_order_release);
    while (peer_st.cmd_seq.load(std::memory_order_acquire) == prev_seq) sched_yield();
    check(peer_st.cmd_ok.load(std::memory_order_acquire) &&
              peer_th->policy.thread_bg_ext == 1 && peer_th->policy.thread_bg_int == 0 &&
              threads::effective_nice_delta(peer_th->policy, false) == 6,
          "peer getpriority(THREAD) reads internal bit (0) and internal clear preserves external BG");
    check(mig_policy_set(kPeerPort, mig::Kobj::kThread, 5, &bg_off, 1) == 0 &&
              peer_th->policy.thread_bg_ext == 0 &&
              threads::effective_nice_delta(peer_th->policy, false) == 0,
          "clearing external THREAD_BACKGROUND_POLICY restores peer nice to 0");

    uint32_t lat_ok = 0x00ff0003u, lat_bad1 = 1u, lat_bad2 = 0x00ff0007u;
    uint32_t thr_ok = 0x00fe0002u, thr_bad1 = 0x00ff0002u, thr_bad2 = 0x00fe0007u;
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 7, &lat_ok, 1) == 0 &&
              mig_policy_get(kSelfPort, mig::Kobj::kThread, 7, 1, 0).words[0] == lat_ok,
          "THREAD_LATENCY_QOS_POLICY valid tier round-trip");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 7, &lat_bad1, 1) == 4 &&
              mig_policy_set(kSelfPort, mig::Kobj::kThread, 7, &lat_bad2, 1) == 4,
          "THREAD_LATENCY_QOS_POLICY rejects invalid tiers");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 8, &thr_ok, 1) == 0 &&
              mig_policy_get(kSelfPort, mig::Kobj::kThread, 8, 1, 0).words[0] == thr_ok,
          "THREAD_THROUGHPUT_QOS_POLICY valid tier round-trip");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 8, &thr_bad1, 1) == 4 &&
              mig_policy_set(kSelfPort, mig::Kobj::kThread, 8, &thr_bad2, 1) == 4,
          "THREAD_THROUGHPUT_QOS_POLICY rejects invalid tiers");

    // Seed QoS via qos_nice_register_main() + SET_SELF; release XNU rejects flavor 9 set,
    // succeeding policy_set strips QoS, failing policy_set leaves QoS intact.
    check(threads::qos_nice_register_main() == 6 /*APP_DEFAULT*/,
          "qos_nice_register_main initializes APP_DEFAULT main thread to USER_INTERACTIVE(6)");
    check(call_ctl(0x100, pp_qos(2 /*BACKGROUND*/, -4), 0, 0x1).err == 0,
          "seed base_qos=BACKGROUND relpri=-4 via SET_SELF");
    uint32_t qp[2] = {3 /*UTILITY*/, static_cast<uint32_t>(-4)};
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 9, qp, 2) == 4,
          "THREAD_QOS_POLICY set rejected with KERN_INVALID_ARGUMENT(4)");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 7, &lat_bad1, 1) == 4 &&
              mig_policy_set(kSelfPort, mig::Kobj::kThread, 4, &tag, 1) == 46,
          "failing policy_set leaves base_qos/relpri intact");
    auto qg = mig_policy_get(kSelfPort, mig::Kobj::kThread, 9, 2, 0);
    check(qg.ret == 0 && qg.count == 2 && qg.words[0] == 2 && static_cast<int32_t>(qg.words[1]) == -4,
          "THREAD_QOS_POLICY get still reads back base_qos=2, relpri=-4 after failed sets");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 3, &imp, 1) == 0,
          "succeeding PRECEDENCE policy_set strips thread QoS");
    auto qg_stripped = mig_policy_get(kSelfPort, mig::Kobj::kThread, 9, 2, 0);
    check(qg_stripped.ret == 0 && qg_stripped.words[0] == 0 && qg_stripped.words[1] == 0 &&
              threads::effective_nice_delta(self_th->policy, false) == 0,
          "succeeding policy_set cleared base_qos/relpri and refreshed nice delta to 0");

    // Item 9: after Mach policy_set strips QoS, SET_SELF on non-wq thread returns EPERM.
    check(call_ctl(0x100, pp_qos(4), 0, 0x1).err == darwin::EPERM_,
          "SET_SELF returns EPERM after Mach thread_policy_set stripped QoS");
    // Item 13: with base_qos == 0, a BACKGROUND or UTILITY override must NOT demote nice to +6/+2.
    check(call_ctl(0x040, kSelfPort, pp_qos(2 /*BACKGROUND*/), 0x801).err == 0 &&
              threads::effective_nice_delta(self_th->policy, false) == 0,
          "base_qos==0 with BACKGROUND override stays nice 0 (no demotion)");
    check(threads::effective_nice_delta(self_th->policy, /*proc_bg_clamp=*/true) == 6,
          "base_qos==0 still honors explicit proc_bg_clamp (+6)");
    check(call_ctl(0x080, kSelfPort, 0x801).err == 0, "clean up base_qos==0 override");

    // Error paths.
    check(mig_policy_set(kSelfPort, mig::Kobj::kTask, 3, &imp, 1) == 4, "policy_set rejects non-kThread");
    check(mig_policy_get(kSelfPort, mig::Kobj::kTask, 3, 1, 0).ret == 4, "policy_get rejects non-kThread");
    check(mig_policy_set(kDeadPort, mig::Kobj::kThread, 3, &imp, 1) == 4, "policy_set rejects exited local port");
    check(mig_policy_get(kDeadPort, mig::Kobj::kThread, 3, 1, 0).ret == 4, "policy_get rejects exited local port");
    check(mig_policy_get(kSelfPort, mig::Kobj::kThread, 2, 3, 0).ret == 4, "policy_get rejects short count");
    check(mig_policy_get(kSelfPort, mig::Kobj::kThread, 99, 4, 0).ret == 4, "policy_get rejects unknown flavor");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 99, &imp, 1) == 4, "policy_set rejects unknown flavor");
    check(mig_policy_get(kSelfPort, mig::Kobj::kThread, 1, 1, 0, 8).ret == 4, "policy_get rejects truncated msg");
    check(mig_policy_set(kSelfPort, mig::Kobj::kThread, 3, &imp, 1, 4) == 4, "policy_set rejects cnt > avail");
  }

  // 4. Static workqueue worker tests (Items 3, 4, 5, 8, 9) on a real worker pthread.
  {
    WorkerState ws{};
    pthread_t wthr{};
    check(pthread_create(&wthr, nullptr, wq_worker_thread_main, &ws) == 0, "spawn static workqueue worker");
    while (!ws.ready.load(std::memory_order_acquire)) sched_yield();
    ThreadHost* wth = ws.th.load(std::memory_order_acquire);

    // Item 8: thread_policy_set on static workqueue worker returns KERN_POLICY_STATIC (51)
    // across all flavors without stripping QoS or mutating policy.
    uint32_t wimp = 7, wbg = 0x1000, wtag = 1, wqp[2] = {5, 0}, wts = 0;
    check(mig_policy_set(kWorkerPort, mig::Kobj::kThread, 1, &wts, 1) == 51 &&
              mig_policy_set(kWorkerPort, mig::Kobj::kThread, 3, &wimp, 1) == 51 &&
              mig_policy_set(kWorkerPort, mig::Kobj::kThread, 4, &wtag, 1) == 51 &&
              mig_policy_set(kWorkerPort, mig::Kobj::kThread, 5, &wbg, 1) == 51 &&
              mig_policy_set(kWorkerPort, mig::Kobj::kThread, 9, wqp, 2) == 51 &&
              wth->policy.base_qos == 2 && wth->policy.importance == 0 && wth->policy.thread_bg_ext == 0,
          "thread_policy_set returns KERN_POLICY_STATIC(51) on static worker without mutating");

    // Run worker-local checks (Items 4, 5, 9).
    ws.cmd.store(1, std::memory_order_release);
    while (ws.cmd_done.load(std::memory_order_acquire) < 1) sched_yield();
    check(ws.ok.load(std::memory_order_acquire),
          "static worker: PRIO_DARWIN_THREAD EPERM, iopol EINVAL/DEFAULT/PASSIVE, SET_SELF rules");

    // Item 3: BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH (0x400) & RESET (0x200).
    // Non-workqueue threads (self/peer) get EPERM on 0x400 and 0x200.
    check(call_ctl(0x400, kSelfPort, pp_qos(5)).err == darwin::EPERM_,
          "QOS_OVERRIDE_DISPATCH on non-workqueue thread -> EPERM");
    check(call_ctl(0x400, kPeerPort, pp_qos(5)).err == darwin::EPERM_,
          "QOS_OVERRIDE_DISPATCH on non-workqueue peer -> EPERM");
    check(call_ctl(0x200).err == darwin::EPERM_,
          "QOS_OVERRIDE_RESET on non-workqueue thread -> EPERM");

    // Ownership mismatch via ulock_addr skips boost and returns 0.
    uint32_t owner_word = kPeerPort;  // different worker owns queue
    check(call_ctl(0x400, kWorkerPort, pp_qos(6), reinterpret_cast<uint64_t>(&owner_word)).err == 0 &&
              wth->policy.dispatch_override_qos == 0,
          "QOS_OVERRIDE_DISPATCH skips boost when *ulock_addr names another owner");
    owner_word = 0;  // unlocked
    check(call_ctl(0x400, kWorkerPort, pp_qos(6), reinterpret_cast<uint64_t>(&owner_word)).err == 0 &&
              wth->policy.dispatch_override_qos == 0,
          "QOS_OVERRIDE_DISPATCH skips boost when *ulock_addr is 0");
    // Matching owner with low-2-bit lock flags cleared/set -> matches (owner_word | 0x3) == kWorkerPort.
    owner_word = (kWorkerPort & ~3u) | 1u;
    check(call_ctl(0x400, kWorkerPort, pp_qos(5), reinterpret_cast<uint64_t>(&owner_word)).err == 0 &&
              wth->policy.dispatch_override_qos == 5,
          "QOS_OVERRIDE_DISPATCH boosts when (*ulock_addr | 3) == kport");
    // Invalid QoS leaves active override untouched.
    check(call_ctl(0x400, kWorkerPort, 0).err == darwin::EINVAL_ &&
              wth->policy.dispatch_override_qos == 5,
          "QOS_OVERRIDE_DISPATCH qos=0 -> EINVAL without clearing active override");
    // Worker resets override via 0x200.
    ws.cmd.store(2, std::memory_order_release);
    while (ws.cmd_done.load(std::memory_order_acquire) < 2) sched_yield();
    check(ws.ok.load(std::memory_order_acquire), "QOS_OVERRIDE_RESET on worker clears dispatch override");
    // Bad ulock_addr (copy_in fails): conservatively applies boost and returns 0 (matching XNU).
    check(call_ctl(0x400, kWorkerPort, pp_qos(4), 0xdeadbeefull).err == 0 &&
              wth->policy.dispatch_override_qos == 4,
          "QOS_OVERRIDE_DISPATCH conservatively boosts on copy_in fault (matching XNU)");
    // ulock_addr == 0 boosts unconditionally.
    check(call_ctl(0x400, kWorkerPort, pp_qos(6), 0).err == 0 &&
              wth->policy.dispatch_override_qos == 6,
          "QOS_OVERRIDE_DISPATCH with ulock_addr==0 boosts worker");

    ws.stop.store(true, std::memory_order_release);
    pthread_join(wthr, nullptr);
  }

  // 5. bsdthread_ctl QoS, 6-bit ffs mask, relpri validation, SET_SELF, >32 overrides, BG clamp, exit cleanup.
  {
    threads::qos_nice_on_exec();
    // qos_nice_on_exec seeded base_qos = 6 (APP_DEFAULT); verify SET_SELF works on main thread.

    const uint64_t only_override_bits = (1ull << (14 + 4)) | 0x00800000ull;
    check(threads::decode_pthread_priority_qos(only_override_bits) == 0,
          "6-bit mask ignores override bits 14..21 when bits 8..13 are 0");
    check(threads::decode_pthread_priority_qos((1ull << 8) | (1ull << 13)) == 1,
          "multi-bit QoS mask uses ffs (lowest bit wins)");
    check((threads::workq_upcall_flags(only_override_bits) & 0xfffu) == 4u,
          "workq_upcall_flags falls back to default QoS 4 instead of garbage > 6");
    check(threads::decode_pthread_priority_qos(0x20000400ull) == 0, "SCHED_PRI flag decodes to 0");
    check(threads::decode_pthread_priority_qos(0x02000400ull) == 0, "EVENT_MANAGER flag decodes to 0");
    check(threads::decode_pthread_priority_relpri(pp_qos(4, -5)) == -5 &&
              threads::decode_pthread_priority_relpri(pp_qos(4, -20)) == -15 &&
              threads::decode_pthread_priority_relpri(pp_qos(4, 3)) == 0,
          "relpri encode/decode round-trip and [-15, 0] clamping");
    check((threads::workq_upcall_flags(pp_qos(2) | 0x88000000ull) & 0x01010fffu) == 0x01010002u,
          "workq_upcall_flags preserves QoS, OVERCOMMIT, and COOPERATIVE");

    check(call_ctl(0x010).err == darwin::ENOTSUP_, "BSDTHREAD_CTL_SET_QOS returns ENOTSUP");
    check(call_ctl(0x401, kSelfPort, pp_qos(6), 0x111).err == darwin::ENOTSUP_,
          "BSDTHREAD_CTL_QOS_DISPATCH_ASYNCHRONOUS_OVERRIDE_ADD returns ENOTSUP");
    check(call_ctl(0x402, 0, 0x111).err == darwin::ENOTSUP_,
          "BSDTHREAD_CTL_QOS_DISPATCH_ASYNCHRONOUS_OVERRIDE_RESET returns ENOTSUP");
    check(call_ctl(0x020, kSelfPort).err == darwin::EINVAL_, "BSDTHREAD_CTL_GET_QOS returns EINVAL");
    check(call_ctl(0x080, kSelfPort, 0x111, 1).err == darwin::EINVAL_,
          "BSDTHREAD_CTL_QOS_OVERRIDE_END rejects non-zero arg3");

    check(call_ctl(0x100, pp_qos(4), 0, 0x4 | 0x8).err == darwin::EINVAL_,
          "SET_SELF rejects FIXEDPRIORITY | TIMESHARE");
    check(call_ctl(0x100, pp_qos(2, -6), 0, 0x1).err == 0,
          "SET_SELF flags=0x1 sets base_qos=BACKGROUND relpri=-6");
    auto qg_self = mig_policy_get(kSelfPort, mig::Kobj::kThread, 9, 2, 0);
    check(qg_self.ret == 0 && qg_self.words[0] == 2 && static_cast<int32_t>(qg_self.words[1]) == -6,
          "THREAD_QOS_POLICY sees base_qos and relpri set via SET_SELF");
    check(threads::effective_nice_delta(self_th->policy, false) == 6, "BACKGROUND nice delta is +6");

    check(call_ctl(0x100, pp_qos(6), 0, 0).err == 0 && self_th->policy.base_qos == 2,
          "SET_SELF flags=0 returns 0 without mutating base_qos");
    check(call_ctl(0x100, 0, 0, 0x1).err == darwin::EINVAL_ && self_th->policy.base_qos == 2,
          "SET_SELF flags=0x1 qos=0 -> EINVAL without mutating");
    const uint64_t qos4_raw0 = (1ull << (8 + 3));
    const uint64_t qos4_raw1 = (1ull << (8 + 3)) | 0x01u;
    const uint64_t qos4_raw_lo = (1ull << (8 + 3)) | 0xefu;
    check(call_ctl(0x100, qos4_raw0, 0, 0x1).err == darwin::EINVAL_ &&
              call_ctl(0x100, qos4_raw1, 0, 0x1).err == darwin::EINVAL_ &&
              call_ctl(0x100, qos4_raw_lo, 0, 0x1).err == darwin::EINVAL_ &&
              self_th->policy.base_qos == 2 && self_th->policy.qos_relpri == -6,
          "SET_SELF rejects out-of-range raw relpri without clamping or mutating");
    const uint64_t ovr_flag_pp = pp_qos(4) | 0x00800000ull | (1ull << (14 + 4));
    check(call_ctl(0x100, ovr_flag_pp, 0, 0x1).err == darwin::EINVAL_ && self_th->policy.base_qos == 2,
          "SET_SELF flags=0x1 rejects kPrioOverrideQosFlag when !(flags & 0x40)");
    check(call_ctl(0x100, pp_qos(4), 0, 0x1 | 0x40).err == darwin::EINVAL_ &&
              call_ctl(0x100, ovr_flag_pp, 0, 0x1 | 0x40).err == darwin::EINVAL_ &&
              call_ctl(0x100, pp_qos(4) | 0x08000000ull | 0x00800000ull, 0, 0x1 | 0x40).err == darwin::EINVAL_ &&
              self_th->policy.base_qos == 2 && self_th->policy.dispatch_override_qos == 0,
          "SET_SELF flags&0x40 requires cooperative + override flag + non-zero override QoS");

    check(call_ctl(0x040, 0, 0, 0x111).err == darwin::EINVAL_,
          "QOS_OVERRIDE_START(kport=0, qos=0) -> EINVAL before ESRCH");
    check(call_ctl(0x400, 0, 0).err == darwin::EINVAL_,
          "QOS_OVERRIDE_DISPATCH(kport=0, qos=0) -> EINVAL before ESRCH");
    check(call_ctl(0x040, 0, pp_qos(6), 0x111).err == darwin::ESRCH_, "QOS_OVERRIDE_START(kport=0) -> ESRCH");
    check(call_ctl(0x080, 0, 0x111).err == darwin::ESRCH_, "QOS_OVERRIDE_END(kport=0) -> ESRCH");
    check(call_ctl(0x400, 0, pp_qos(6)).err == darwin::ESRCH_, "QOS_OVERRIDE_DISPATCH(kport=0) -> ESRCH");
    check(threads::effective_nice_delta(self_th->policy, false) == 6,
          "kport=0 guards did not mutate calling thread");
    check(call_ctl(0x040, kSelfPort, 0, 0x111).err == darwin::EINVAL_, "QOS_OVERRIDE_START qos=0 -> EINVAL");

    // Refcounted explicit overrides.
    check(call_ctl(0x040, kSelfPort, pp_qos(3), 0xAAA).err == 0, "START res=AAA qos=UTILITY(3)");
    check(threads::effective_nice_delta(self_th->policy, false) == 2, "UTILITY override lifts +6 -> +2");
    check(call_ctl(0x040, kSelfPort, pp_qos(6), 0xAAA).err == 0, "nested START res=AAA qos=UI(6)");
    check(threads::effective_nice_delta(self_th->policy, false) == 0,
          "UI(6) override clamps strictly to 0 (no negative boost)");
    check(call_ctl(0x040, kSelfPort, pp_qos(3), 0xBBB).err == 0, "START res=BBB qos=UTILITY(3)");
    check(call_ctl(0x080, kSelfPort, 0xAAA).err == 0, "first END res=AAA keeps refcount=1");
    check(threads::effective_nice_delta(self_th->policy, false) == 0, "nested AAA still active");
    check(call_ctl(0x080, kSelfPort, 0xAAA).err == 0, "second END res=AAA releases AAA");
    check(threads::effective_nice_delta(self_th->policy, false) == 2, "falls back to active BBB UTILITY(+2)");
    check(call_ctl(0x080, kSelfPort, 0xBBB).err == 0, "END res=BBB releases BBB");
    check(threads::effective_nice_delta(self_th->policy, false) == 6, "falls back to base BACKGROUND(+6)");
    check(call_ctl(0x080, kSelfPort, 0xBBB).err == 0 &&
              threads::effective_nice_delta(self_th->policy, false) == 6,
          "extra END does not underflow");

    // Item 12: >32 distinct override resources overflow cleanly without dropping the 33rd+.
    bool add_many_ok = true;
    for (uint64_t r = 1; r <= 32; ++r)
      add_many_ok = add_many_ok && call_ctl(0x040, kSelfPort, pp_qos(2), 0x10000 + r).err == 0;
    add_many_ok = add_many_ok && call_ctl(0x040, kSelfPort, pp_qos(3), 0x10000 + 35).err == 0;
    add_many_ok = add_many_ok && call_ctl(0x040, kSelfPort, pp_qos(6), 0x10000 + 35).err == 0;  // nested overflow
    add_many_ok = add_many_ok && call_ctl(0x040, kSelfPort, pp_qos(3), 0x10000 + 40).err == 0;
    check(add_many_ok && threads::effective_nice_delta(self_th->policy, false) == 0,
          "33rd+ distinct override resources stored in overflow list and lift nice to 0");
    for (uint64_t r = 1; r <= 32; ++r) (void)call_ctl(0x080, kSelfPort, 0x10000 + r);
    check(threads::effective_nice_delta(self_th->policy, false) == 0,
          "overflow resource #35 (UI) stays active after all 32 inline slots released");
    check(call_ctl(0x080, kSelfPort, 0x10000 + 35).err == 0 &&
              threads::effective_nice_delta(self_th->policy, false) == 0,
          "first END on nested overflow resource #35 keeps refcount=1");
    check(call_ctl(0x080, kSelfPort, 0x10000 + 35).err == 0 &&
              threads::effective_nice_delta(self_th->policy, false) == 2,
          "second END on overflow resource #35 falls back to overflow resource #40 (UTILITY +2)");
    check(call_ctl(0x080, kSelfPort, ~uint64_t{0}).err == 0 &&
              threads::effective_nice_delta(self_th->policy, false) == 6 &&
              self_th->policy.override_overflow == nullptr,
          "wildcard END releases and frees remaining overflow nodes");

    // Process BG clamp MUST NOT be bypassed by overrides or UI base QoS.
    check(call_ctl(0x040, kSelfPort, pp_qos(6), 0xCCC).err == 0, "START res=CCC qos=UI(6)");
    check(call_setprio(4, 0, 0x1000).err == 0, "enable PRIO_DARWIN_PROCESS BG clamp");
    check(threads::effective_nice_delta(self_th->policy, proc::bg_clamp_self()) == 6,
          "override does NOT bypass process BG clamp");
    check(call_setprio(4, 0, 0).err == 0, "clear PRIO_DARWIN_PROCESS BG clamp");
    check(threads::effective_nice_delta(self_th->policy, proc::bg_clamp_self()) == 0,
          "clearing process BG clamp restores override delta 0");
    check(call_ctl(0x080, kSelfPort, 0xCCC).err == 0, "END explicit START res=CCC");

    // Wildcard END decrements all explicit entries.
    check(call_ctl(0x040, kSelfPort, pp_qos(5), 0xE01).err == 0 &&
              call_ctl(0x040, kSelfPort, pp_qos(3), 0xE02).err == 0,
          "add two explicit overrides for wildcard END");
    check(call_ctl(0x080, kSelfPort, ~uint64_t{0}).err == 0, "wildcard END");
    check(threads::effective_nice_delta(self_th->policy, false) == 6, "wildcard END cleared both");

    // Worker reset clears overrides (including overflow), thread_bg_int/ext, t_iopol, latency/throughput.
    IoPolParam tp{1, 0, 3 /*THROTTLE*/};
    uint32_t wlat = 0x00ff0004u, wthr = 0x00fe0005u;
    check(call_ctl(0x040, kSelfPort, pp_qos(6), 0xF01).err == 0 &&
              call_setprio(3, 0, 0x1000).err == 0 &&
              call_iopol(2, &tp).err == 0 &&
              mig_policy_set(kSelfPort, mig::Kobj::kThread, 7, &wlat, 1) == 0 &&
              mig_policy_set(kSelfPort, mig::Kobj::kThread, 8, &wthr, 1) == 0,
          "dirty thread state before worker reset");
    threads::qos_nice_worker_reset(3 /*UTILITY*/);
    IoPolParam tp_after{1, 0, -1};
    check(self_th->policy.base_qos == 3 && self_th->policy.dispatch_override_qos == 0 &&
              self_th->policy.latency_qos == 0 && self_th->policy.throughput_qos == 0 &&
              self_th->policy.workq_worker == 1 && !threads::qos_nice_is_background() &&
              call_iopol(1, &tp_after).err == 0 && tp_after.policy == 0 &&
              threads::effective_nice_delta(self_th->policy, false) == 2,
          "worker reset clears overrides, thread_bg, t_iopol, and latency/throughput");

    check(call_ctl(0x040, kSelfPort, pp_qos(6), 0xF02).err == 0, "add override before exit");
    threads::qos_nice_on_exit();
    check(self_th->policy.base_qos == 0 && self_th->policy.dead == 1 &&
              self_th->policy.override_overflow == nullptr &&
              threads::effective_nice_delta(self_th->policy, false) == 0,
          "thread exit cleanup clears overrides/policy and marks thread dead");
    self_th->policy.reset_unlocked();
  }

  // Stop peer thread cleanly via real thread_retire().
  peer_st.cmd.store(2, std::memory_order_release);
  pthread_join(peer_thr, nullptr);

  // 6. Item 1: Production signals.cpp retirement (>kMaxRetired=256 triggers munmap reclaim)
  //    concurrent with real proc::fork() and live pin/refresh readers.
  {
    constexpr int kBurst = 264;
    RetireBurstState burst{};
    pthread_t thrs[kBurst];
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    int spawned = 0;
    for (int i = 0; i < kBurst; ++i) {
      if (pthread_create(&thrs[i], &attr, retire_burst_worker, &burst) == 0) ++spawned;
    }
    pthread_attr_destroy(&attr);
    check(spawned == kBurst, "spawn 264 real threads to exceed kMaxRetired=256");
    while (burst.prepared.load(std::memory_order_acquire) < spawned) sched_yield();

    // Release all 264 threads simultaneously into real thread_retire() while main hammers
    // pinned lookups, process refreshes, and concurrent proc::fork() calls!
    burst.release.store(true, std::memory_order_release);
    int forks_ok = 0;
    constexpr int kForks = 12;
    for (int f = 0; f < kForks; ++f) {
      for (int k = 0; k < 20; ++k) {
        if (call_ctl(0x040, kStressPort, pp_qos(6), 0x1234).err == 0)
          (void)call_ctl(0x080, kStressPort, 0x1234);
        if ((k & 7) == 0) threads::qos_nice_refresh_process();
      }
      fflush(stdout);
      trap::Sys fr = proc::fork();
      if (fr.err == 0 && fr.v1 == 1) {
        // threads_retired_reset() already ran inside proc::fork() -> threads::reset_after_fork(),
        // touching active_refs on every entry of g_retired without faulting on unmapped blocks.
        _exit(0);
      }
      if (fr.err == 0) {
        pid_t hp = proc::host_pid_of(static_cast<int32_t>(fr.v0));
        int wst = 0;
        if (hp > 0 && waitpid(hp, &wst, 0) == hp && WIFEXITED(wst) && WEXITSTATUS(wst) == 0)
          ++forks_ok;
      }
    }
    for (int i = 0; i < spawned; ++i) pthread_join(thrs[i], nullptr);
    check(burst.retired.load(std::memory_order_acquire) == spawned && forks_ok == kForks,
          "production signals.cpp retirement (>256 munmap) + concurrent proc::fork() passed cleanly");
  }

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
