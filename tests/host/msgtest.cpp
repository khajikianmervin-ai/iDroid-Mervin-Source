// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Mach message passing (kernel/ipc.cpp): a round trip of a complex message
// carrying one out-of-line memory descriptor. The received descriptor's deallocate bit
// says whether the receiver owns the memory, as XNU's ipc_kmsg_deflate_memory_descriptor
// sets it: deallocate is true for a virtual copy and false for a physical one
// (mach_msg_destroy frees the memory only when it is true).
//   scripts/test-host.sh
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "../../kernel/commpage.h"
#include "../../kernel/ipc.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/vm.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
  abort();
}

// What kernel/ipc.cpp uses from the rest of ikernel; this test links it with shm.cpp only.
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
static std::atomic<uint64_t> g_test_abs_time{0};
namespace commpage {
uint64_t absolute_time() { return g_test_abs_time.load(std::memory_order_acquire); }
}
namespace memobj {
void note_region(uint64_t, uint64_t) {}
}  // namespace memobj
namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  void* p = calloc(1, size ? size : 1);
  if (!p) return 12;  // ENOMEM
  *addr = reinterpret_cast<uint64_t>(p);
  return 0;
}
int deallocate(uint64_t addr, uint64_t size) {
  (void)size;
  free(reinterpret_cast<void*>(addr));
  return 0;
}
}  // namespace vm
namespace proc {
Cred g_cred{};
Cred& cred() { return g_cred; }
int32_t asid() { return 100000; }
}  // namespace proc
namespace trap {
int32_t audit_auid_of(int32_t) { return -1; }
}  // namespace trap
namespace gpu {
void event_port_gone(uint64_t) {}
}
namespace memobj {
void port_gone(uint64_t) {}
void task_gone(int) {}
}
namespace fileport {
void collect() {}
void port_gone(uint64_t) {}
}
namespace iosurface {
void port_gone(uint32_t) {}
}
namespace mig {
bool parse(Request&) { return false; }
uint64_t serve(trap::Ctx&, Kobj, const Request&, uint8_t*, uint32_t, uint32_t* out_size,
               uint64_t* reply_notifier) {
  *out_size = 0;
  *reply_notifier = 0;
  return 0;
}
}  // namespace mig
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

struct Received {
  uint32_t size, copy, type, deallocate;
  uint64_t address;
};

// Sends one complex message with an OOL memory descriptor (copy option `copy`, the
// sender keeps the memory) to `port`, receives it, and reports the descriptor as the
// receiver sees it.
static Received roundtrip(uint32_t port, uint32_t copy, uint32_t payload_size) {
  static uint8_t payload[256];
  for (uint32_t i = 0; i < payload_size; ++i) payload[i] = static_cast<uint8_t>(i * 7 + 1);

  uint8_t msg[24 + 4 + 16 + 8] = {};
  uint32_t bits = 0x80000000u | 20;  // MACH_MSGH_BITS_COMPLEX, remote MAKE_SEND
  uint32_t size = sizeof msg, remote = port, local = 0, id = 0x4242, ndesc = 1;
  uint64_t address = reinterpret_cast<uint64_t>(payload);
  memcpy(msg, &bits, 4);
  memcpy(msg + 4, &size, 4);
  memcpy(msg + 8, &remote, 4);
  memcpy(msg + 12, &local, 4);
  memcpy(msg + 20, &id, 4);
  memcpy(msg + 24, &ndesc, 4);
  memcpy(msg + 28, &address, 8);
  msg[28 + 8] = 0;  // deallocate: the sender keeps its memory
  msg[28 + 9] = static_cast<uint8_t>(copy);
  msg[28 + 11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
  memcpy(msg + 28 + 12, &payload_size, 4);

  trap::Ctx ctx{};
  ipc::MsgArgs a{};
  a.options = 1;  // MACH_SEND_MSG
  a.bits = bits;
  a.send_size = size;
  a.remote = port;
  a.id = id;
  a.buf = reinterpret_cast<uint64_t>(msg);
  uint64_t r = ipc::mach_msg(ctx, a);
  check(r == ipc::MACH_MSG_SUCCESS, "send");

  uint8_t rcv[512 + 68] = {};
  ipc::MsgArgs b{};
  b.options = 2;  // MACH_RCV_MSG
  b.buf = reinterpret_cast<uint64_t>(rcv);
  b.rcv_size = sizeof rcv;
  b.rcv_name = port;
  r = ipc::mach_msg(ctx, b);
  check(r == ipc::MACH_MSG_SUCCESS, "receive");

  Received got{};
  uint32_t rbits, rsize, rndesc;
  memcpy(&rbits, rcv, 4);
  memcpy(&rsize, rcv + 4, 4);
  memcpy(&rndesc, rcv + 24, 4);
  check((rbits & 0x80000000u) != 0, "received complex");
  check(rsize == size, "received size");
  check(rndesc == 1, "received descriptor count");
  memcpy(&got.address, rcv + 28, 8);
  got.deallocate = rcv[28 + 8];
  got.copy = rcv[28 + 9];
  got.type = rcv[28 + 11];
  memcpy(&got.size, rcv + 28 + 12, 4);
  check(got.type == 1 && got.copy == copy && got.size == payload_size, "received descriptor");
  if (got.address) {
    check(memcmp(reinterpret_cast<void*>(got.address), payload, payload_size) == 0, "received memory");
    vm::deallocate(got.address, got.size);
  }
  uint32_t trailer_size;
  memcpy(&trailer_size, rcv + rsize + 4, 4);
  check(trailer_size == 8, "received trailer");
  return got;
}

// Semaphore waiters woken in another thread, and the semaphore's end right after. Each round
// starts `n` threads waiting on a new semaphore, runs `then` once all of them are asleep in the
// wait, and counts what the waits returned.
struct SemWaits {
  uint32_t sem;
  std::atomic<int> success, terminated, other;
};

static void* sem_waiter(void* arg) {
  SemWaits& w = *static_cast<SemWaits*>(arg);
  uint64_t r = ipc::semaphore_wait(w.sem, 3000000000ll);
  (r == 0 ? w.success : r == 37 ? w.terminated : w.other)++;
  return nullptr;
}

static bool sem_round(int n, void (*then)(uint32_t sem), int success, int terminated) {
  SemWaits w{ipc::semaphore_create(0), {0}, {0}, {0}};
  pthread_t t[4];
  for (int i = 0; i < n; ++i)
    if (pthread_create(&t[i], nullptr, sem_waiter, &w) != 0) fatal("msgtest: no thread");
  while (ipc::semaphore_waiters(w.sem) < n) usleep(50);
  then(w.sem);
  for (int i = 0; i < n; ++i) pthread_join(t[i], nullptr);
  return w.success == success && w.terminated == terminated && w.other == 0;
}

static void check_sem_rounds(int n, void (*then)(uint32_t sem), int success, int terminated, const char* what) {
  int bad = 0;
  for (int i = 0; i < 100; ++i) bad += !sem_round(n, then, success, terminated);
  if (bad) fprintf(stderr, "%d of 100 rounds differ: ", bad);
  check(bad == 0, what);
}

int main() {
  shm::init();
  ipc::init(static_cast<int32_t>(getpid()));
  uint32_t port = ipc::port_allocate(1);  // MACH_PORT_RIGHT_RECEIVE

  Received virt = roundtrip(port, 1, 64);  // MACH_MSG_VIRTUAL_COPY
  check(virt.deallocate == 1, "virtual copy: receiver deallocates");

  Received phys = roundtrip(port, 0, 64);  // MACH_MSG_PHYSICAL_COPY
  check(phys.deallocate == 0, "physical copy: receiver keeps it");

  // A registry entry's port: one, whoever looks it up, until its last reference goes.
  {
    uint32_t a = ipc::io_object_port(7), b = ipc::io_object_port(7), c = ipc::io_object_port(8);
    uint64_t node = 0;
    check(a && a == b, "registry entry looked up again: the same name");
    check(c && c != a, "another entry: another name");
    check(ipc::kobject_of(b, &node) == mig::Kobj::kIoObject && node == 7, "the name is the entry's");
    ipc::port_deallocate(a);
    check(ipc::kobject_of(a, &node) == mig::Kobj::kIoObject, "released once, a reference is left");
    ipc::port_deallocate(a);
    check(ipc::kobject_of(a, nullptr) == mig::Kobj::kNone, "released twice, the name is gone");
    uint32_t d = ipc::io_object_port(7);
    check(d && ipc::kobject_of(d, &node) == mig::Kobj::kIoObject && node == 7, "looked up after that: a port again");
    // More lookups without a release than the table has ports (65536): fatal() ends this test
    // where each takes one.
    bool same = true;
    for (int i = 0; i < 100000; ++i) same &= ipc::io_object_port(7) == d;
    check(same, "100000 lookups without a release: still the one name");
  }
  // A node past the fixed table the entry ports were once kept in (8192): it is one port too.
  {
    uint32_t a = ipc::io_object_port(40000), b = ipc::io_object_port(40000);
    uint64_t node = 0;
    check(a && a == b, "a registry entry past 8192: one name too");
    check(ipc::kobject_of(b, &node) == mig::Kobj::kIoObject && node == 40000, "and it is the entry");
    ipc::port_deallocate(a);
    ipc::port_deallocate(b);
  }

  // A watcher wins the race with failed-spawn cleanup. The parent then
  // attempts to tear down the same slot after another child has taken it.
  int first = ipc::task_create_for_spawn(101, ipc::current_task());
  check(first >= 0, "allocate first task");
  if (first >= 0) {
    ipc::task_destroy(first, 101);
    int next = ipc::task_create_for_spawn(102, ipc::current_task());
    check(next == first, "reuse task slot");
    ipc::task_destroy(first, 101);
    check(ipc::pid_of_task(next) == 102 && ipc::task_port_name(next, 102) != 0,
          "late cleanup preserves the new task and its port");
    if (next >= 0) ipc::task_destroy(next, 102);
    check(ipc::pid_of_task(next) == -1, "current owner can retire task");
  }

  {
    // bsdthread_terminate ends the thread whose port its name stands for, and nothing else:
    // a semaphore under that name (the thread's own name let go of and reused) lives on.
    uint32_t sem = ipc::semaphore_create(0);
    ipc::kobject_destroy(sem);
    check(ipc::kobject_of(sem) == mig::Kobj::kSemaphore, "a semaphore outlives kobject_destroy");
    check(ipc::semaphore_signal(sem, false) == 0, "the semaphore still signals");
    check(ipc::semaphore_wait(sem, 0) == 0, "and its count is still there to take");
    check(ipc::semaphore_destroy(sem) == 0, "its owner can still destroy it");
    uint32_t thread = ipc::kobject_port(mig::Kobj::kThread, 0);
    ipc::kobject_destroy(thread);
    check(ipc::kobject_of(thread) == mig::Kobj::kNone, "a thread's port dies with it");
  }

  // Handle-only kernel objects (kWorkInterval, kAuditSession) must drop their backing
  // port on last send-right release and on task teardown rather than leaking orphans.
  {
    uint32_t tsz = 0, inuse_before = 0, inuse_after = 0;
    check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_before),
          "port_space_basic_info baseline");
    for (mig::Kobj kind : {mig::Kobj::kWorkInterval, mig::Kobj::kAuditSession}) {
      uint32_t name = ipc::kobject_port(kind, 123);
      uint64_t data = 0;
      check(name != 0 && ipc::kobject_of(name, &data) == kind && data == 123,
            "handle kobject created with expected kind and data");
      check(ipc::port_deallocate(name) == 0, "handle kobject first deallocate succeeds");
      check(ipc::kobject_of(name) == mig::Kobj::kNone, "handle kobject invalid after deallocate");
      check(ipc::port_deallocate(name) != 0, "handle kobject name removed from namespace");
      check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_after) &&
                inuse_after == inuse_before,
            "handle kobject deallocate restores namespace inuse");

      name = ipc::kobject_port(kind, 456);
      check(name != 0 && ipc::port_mod_refs(name, 0 /*MACH_PORT_RIGHT_SEND*/, +1) == 0,
            "handle kobject retain send right");
      check(ipc::port_deallocate(name) == 0 && ipc::kobject_of(name, &data) == kind && data == 456,
            "handle kobject survives while extra send uref remains");
      check(ipc::port_mod_refs(name, 0 /*MACH_PORT_RIGHT_SEND*/, -1) == 0 &&
                ipc::kobject_of(name) == mig::Kobj::kNone,
            "handle kobject released when last send uref drops");
      check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_after) &&
                inuse_after == inuse_before,
            "handle kobject mod_refs(-1) restores namespace inuse");

      // Exceed kMaxPorts (65,536) independently for each object type.
      bool churn_ok = true;
      for (int i = 0; i < 66000; ++i) {
        uint32_t p = ipc::kobject_port(kind, static_cast<uint64_t>(i));
        if (!p || ipc::port_deallocate(p) != 0) {
          churn_ok = false;
          break;
        }
      }
      check(churn_ok, "66000 independent alloc+dealloc cycles without exhausting ports");
      check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_after) &&
                inuse_after == inuse_before,
            "independent churn leaves zero leaked namespace entries");
    }

    // Exercise task teardown with 70,000 unreleased handles (> kMaxPorts) across two tasks.
    const int orig = ipc::current_task();
    bool teardown_ok = true;
    int32_t cpid = 201;
    for (mig::Kobj kind : {mig::Kobj::kWorkInterval, mig::Kobj::kAuditSession}) {
      int ct = ipc::task_create_for_spawn(cpid, orig);
      if (ct < 0) {
        teardown_ok = false;
        break;
      }
      ipc::become_task(ct);
      for (int i = 0; i < 35000; ++i) {
        if (!ipc::kobject_port(kind, static_cast<uint64_t>(i))) {
          teardown_ok = false;
          break;
        }
      }
      ipc::become_task(orig);
      ipc::task_destroy(ct, cpid);
      if (ipc::pid_of_task(ct) != -1) teardown_ok = false;
      ++cpid;
    }
    check(teardown_ok, "task_destroy reclaims 70000 unreleased kWorkInterval/kAuditSession ports");
    check(ipc::port_space_basic_info(ipc::current_task(), tsz, inuse_after) &&
              inuse_after == inuse_before,
          "teardown leaves caller namespace intact");
  }

  // A signal has given the wait its answer by the time the semaphore is destroyed, whether or
  // not the waiter has run since. Only who was not signaled is terminated.
  check_sem_rounds(1, [](uint32_t sem) { ipc::semaphore_signal(sem, false); ipc::semaphore_destroy(sem); }, 1, 0,
                   "semaphore signaled, then destroyed: the waiter succeeds");
  check_sem_rounds(3, [](uint32_t sem) { ipc::semaphore_signal(sem, true); ipc::semaphore_destroy(sem); }, 3, 0,
                   "semaphore signaled for all, then destroyed: every waiter succeeds");
  check_sem_rounds(2, [](uint32_t sem) { ipc::semaphore_signal(sem, false); ipc::semaphore_destroy(sem); }, 1, 1,
                   "semaphore signaled once, then destroyed: one of two waiters succeeds");
  check_sem_rounds(2, [](uint32_t sem) { ipc::semaphore_destroy(sem); }, 0, 2,
                   "semaphore destroyed: its waiters are terminated");

  // A POSIX signal ends the wait, and a semaphore's signal after it is for the next one.
  {
    struct sigaction sa {};
    sa.sa_handler = [](int) {};  // no SA_RESTART
    sigaction(SIGUSR2, &sa, nullptr);
    static uint32_t sem;
    static std::atomic<bool> done;
    int bad = 0;
    for (int i = 0; i < 100; ++i) {
      sem = ipc::semaphore_create(0);
      done = false;
      pthread_t t;
      if (pthread_create(&t, nullptr, [](void*) -> void* {
            uint64_t r = ipc::semaphore_wait(sem, 3000000000ll);
            done = true;
            return reinterpret_cast<void*>(r);
          }, nullptr) != 0)
        fatal("msgtest: no thread");
      while (ipc::semaphore_waiters(sem) < 1) usleep(50);
      // Again until it is done: the first may come before the thread is asleep.
      while (!done) { pthread_kill(t, SIGUSR2); usleep(50); }
      void* r;
      pthread_join(t, &r);
      ipc::semaphore_signal(sem, false);
      bad += reinterpret_cast<uint64_t>(r) != 14 || ipc::semaphore_wait(sem, 0) != 0;
      ipc::semaphore_destroy(sem);
    }
    check(bad == 0, "a wait interrupted by a POSIX signal is aborted, and the next takes the semaphore's");
  }

  // Batched port-ready notification and receive_into queue state.
  {
    // The two hooks count apart: with a batch hook set, watch_main must not fall back to
    // the single hook, and the port set is empty at registration, so no direct call either.
    static std::atomic<int> batch_hits{0}, single_hits{0};
    static std::atomic<uint64_t> last_cookie{0};
    ipc::set_ready_batch_hook([](const uint64_t* cookies, int count) {
      if (count > 0) last_cookie.store(cookies[count - 1], std::memory_order_release);
      batch_hits.fetch_add(count, std::memory_order_release);
    });
    uint32_t pset = ipc::port_allocate(3);  // MACH_PORT_RIGHT_PORT_SET
    uint32_t m1 = ipc::port_allocate(1);
    uint32_t m2 = ipc::port_allocate(1);
    ipc::port_insert_member(m1, pset);
    ipc::port_insert_member(m2, pset);
    ipc::set_ready_hook(pset, [](uint64_t) { single_hits.fetch_add(1, std::memory_order_release); },
                        0xfeedfaceULL);

    trap::Ctx ctx{};
    for (uint32_t dest : {m1, m1, m2}) {
      uint8_t msg[24] = {};
      uint32_t bits = 20, sz = sizeof msg, id = 0x1111;
      memcpy(msg, &bits, 4);
      memcpy(msg + 4, &sz, 4);
      memcpy(msg + 8, &dest, 4);
      memcpy(msg + 20, &id, 4);
      ipc::MsgArgs a{};
      a.options = 1;
      a.bits = bits;
      a.send_size = sz;
      a.remote = dest;
      a.id = id;
      a.buf = reinterpret_cast<uint64_t>(msg);
      check(ipc::mach_msg(ctx, a) == ipc::MACH_MSG_SUCCESS, "send to pset member");
    }
    for (int w = 0; w < 50 && batch_hits.load(std::memory_order_acquire) == 0; ++w) usleep(2000);
    check(batch_hits.load(std::memory_order_acquire) >= 1 &&
              last_cookie.load(std::memory_order_acquire) == 0xfeedfaceULL,
          "batch ready hook delivered port-set readiness");
    check(single_hits.load(std::memory_order_acquire) == 0,
          "single ready hook unused while a batch hook is set");

    uint8_t rcv[64] = {};
    uint32_t osz = 0, omember = 0;
    bool omore = false;
    check(ipc::receive_into(pset, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz, &omember,
                            &omore) == 0 &&
              omember == m1 && omore,
          "receive_into reports first member and remaining queue state");
    check(ipc::receive_into(pset, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz, &omember,
                            &omore) == 0 &&
              omember == m1 && omore,
          "receive_into reports second member and remaining queue state");
    check(ipc::receive_into(pset, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz, &omember,
                            &omore) == 0 &&
              omember == m2 && !omore,
          "receive_into reports final member and drained state");
    ipc::clear_ready_hook(pset, 0xfeedfaceULL);
  }

  // mk_timer_arm must still kick timer_main after CNTVCT_EL0 advances across suspend
  // (both when the cached deadline elapsed and when partial suspend leaves mono behind).
  {
    constexpr uint64_t kHz = 24000000ull;
    auto mono_ms = []() {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
    };
    uint32_t t1 = ipc::mk_timer_create();
    uint32_t t2 = ipc::mk_timer_create();
    check(t1 != 0 && t2 != 0, "create mk_timers");

    // Case 1: full elapsed cached deadline across suspend.
    g_test_abs_time.store(100 * kHz, std::memory_order_release);
    check(ipc::mk_timer_arm(t1, 160 * kHz) == 0, "arm long timer before suspend");
    usleep(20000);
    // Simulate 120s suspend jump in hardware counter while CLOCK_MONOTONIC stayed frozen.
    g_test_abs_time.store(220 * kHz, std::memory_order_release);
    check(ipc::mk_timer_arm(t2, 220 * kHz + kHz / 100) == 0, "arm short timer after full suspend");
    usleep(15000);
    g_test_abs_time.store(220 * kHz + kHz / 50, std::memory_order_release);
    bool fired = false;
    for (int w = 0; w < 100; ++w) {
      uint32_t sz = 0;
      if (ipc::peek(t2, &sz) && sz > 0) { fired = true; break; }
      usleep(5000);
    }
    check(fired, "short timer after suspend fires promptly despite stale deadline");
    uint8_t drain[128];
    uint32_t osz = 0;
    ipc::receive_into(t1, 2 | 0x100 /*RCV_TIMEOUT*/, reinterpret_cast<uint64_t>(drain), sizeof drain, &osz);
    ipc::receive_into(t2, 2 | 0x100 /*RCV_TIMEOUT*/, reinterpret_cast<uint64_t>(drain), sizeof drain, &osz);

    // Case 2: partial suspend jump (cached cntvct deadline > new cntvct deadline, but mono wake > want).
    g_test_abs_time.store(300 * kHz, std::memory_order_release);
    check(ipc::mk_timer_arm(t1, 300 * kHz + (kHz / 5)) == 0, "arm 200ms timer before partial suspend");
    usleep(20000);
    uint64_t t_arm = mono_ms();
    g_test_abs_time.store(300 * kHz + (kHz * 150 / 1000), std::memory_order_release);
    // +80ms from jumped time = 300.23s (> 300.20s cached), yet only 80ms away vs 180ms mono remaining.
    check(ipc::mk_timer_arm(t2, 300 * kHz + (kHz * 230 / 1000)) == 0, "arm timer after partial suspend");
    usleep(85000);
    g_test_abs_time.store(300 * kHz + (kHz * 235 / 1000), std::memory_order_release);
    fired = false;
    for (int w = 0; w < 40; ++w) {
      uint32_t sz = 0;
      if (ipc::peek(t2, &sz) && sz > 0) { fired = true; break; }
      usleep(2000);
    }
    uint64_t elapsed_ms = mono_ms() - t_arm;
    check(fired && elapsed_ms < 160, "partial-suspend skew wakes on CLOCK_MONOTONIC bound");
    ipc::mk_timer_destroy(t1);
    ipc::mk_timer_destroy(t2);
  }

  // ipc::port_destroy (MIG 3205 mach_port_destroy): destroys all rights for a name.
  {
    const int orig = ipc::current_task();
    const int32_t orig_pid = ipc::pid_of_task(orig);
    uint32_t tsz = 0, base_inuse = 0, inuse = 0, type = 0, refs = 0;
    check(ipc::port_space_basic_info(orig, tsz, base_inuse), "port_destroy baseline inuse");

    // 1. Special names, invalid names, and invalid/mismatched tasks.
    check(ipc::port_destroy(orig, 0) == 0, "port_destroy MACH_PORT_NULL returns KERN_SUCCESS");
    check(ipc::port_destroy(orig, ~0u) == 0, "port_destroy MACH_PORT_DEAD returns KERN_SUCCESS");
    check(ipc::port_destroy(orig, 0x999903u) == 15, "port_destroy absent name returns KERN_INVALID_NAME");
    check(ipc::port_destroy(orig, 0x1234u) == 15, "port_destroy malformed name returns KERN_INVALID_NAME");
    check(ipc::port_destroy(-1, 0) == 16, "port_destroy invalid task returns KERN_INVALID_TASK");
    check(ipc::port_destroy(orig, 0, orig_pid + 1) == 16,
          "port_destroy pid mismatch returns KERN_INVALID_TASK even for MACH_PORT_NULL");
    check(ipc::port_destroy(orig, ~0u, orig_pid + 1) == 16,
          "port_destroy pid mismatch returns KERN_INVALID_TASK even for MACH_PORT_DEAD");

    // 2. Receive-only port: freed completely and invalid afterward.
    {
      uint32_t p = ipc::port_allocate(1);
      check(p != 0 && ipc::port_destroy(orig, p, orig_pid) == 0, "port_destroy receive-only succeeds");
      check(ipc::port_type(p, &type) == 15, "receive-only name invalid after port_destroy");
      check(ipc::port_destroy(orig, p) == 15, "second port_destroy returns KERN_INVALID_NAME");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "receive-only port_destroy restores inuse");
    }

    // 3. Receive + multiple send urefs on one name, with NO_SENDERS armed.
    {
      uint32_t p = ipc::port_allocate(1);
      uint32_t ns_rx = ipc::port_allocate(1);
      uint32_t prev = 0;
      check(ipc::port_insert_right(p, p, 20 /*MAKE_SEND*/) == 0 &&
                ipc::port_mod_refs(p, 0, +2) == 0,
            "build combined receive + 3 send entry");
      check(ipc::port_request_notification(p, 70 /*NO_SENDERS*/, 1, ns_rx, 21 /*MAKE_SEND_ONCE*/, &prev) == 0 &&
                prev == 0,
            "arm NO_SENDERS on combined entry");
      check(ipc::port_destroy(orig, p) == 0, "port_destroy combined entry succeeds");
      check(ipc::port_type(p, &type) == 15, "combined name invalid after port_destroy");
      uint8_t nbuf[64] = {};
      uint32_t nsz = 0, nid = 0;
      check(ipc::receive_into(ns_rx, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 70),
            "port_destroy combined entry fires NO_SENDERS");
      check(ipc::port_destroy(orig, ns_rx) == 0, "cleanup ns_rx");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "combined port_destroy restores inuse");
    }

    // 4. Send-only right (multiple urefs), send-once right (live and stale), and PORT_DELETED.
    {
      const int32_t peer_pid = 301;
      int peer = ipc::task_create_for_spawn(peer_pid, orig);
      check(peer >= 0, "create peer task for cross-task port_destroy tests");
      if (peer >= 0) {
        auto send_right = [](uint32_t bridge_tx, uint32_t right_port, uint32_t disp) {
          uint8_t msg[24] = {};
          uint32_t bits = 19 /*COPY_SEND*/ | (disp << 8);
          uint32_t sz = sizeof msg, id = 0x5501;
          memcpy(msg, &bits, 4);
          memcpy(msg + 4, &sz, 4);
          memcpy(msg + 8, &bridge_tx, 4);
          memcpy(msg + 12, &right_port, 4);
          memcpy(msg + 20, &id, 4);
          trap::Ctx ctx{};
          ipc::MsgArgs a{};
          a.options = 1;
          a.bits = bits;
          a.send_size = sz;
          a.remote = bridge_tx;
          a.local = right_port;
          a.id = id;
          a.buf = reinterpret_cast<uint64_t>(msg);
          return ipc::mach_msg(ctx, a) == ipc::MACH_MSG_SUCCESS;
        };
        auto recv_right = [](uint32_t bridge_rx, uint32_t* out_name) {
          uint8_t rcv[64] = {};
          uint32_t osz = 0;
          if (ipc::receive_into(bridge_rx, 2, reinterpret_cast<uint64_t>(rcv), sizeof rcv, &osz) != 0)
            return false;
          memcpy(out_name, rcv + 8, 4);
          return *out_name != 0;
        };

        uint32_t bridge_rx = ipc::port_allocate(1);
        check(ipc::special_port_set(peer, 4, bridge_rx) == 0, "publish bridge to peer");
        ipc::become_task(peer);
        uint32_t bridge_tx = 0;
        check(ipc::special_port_get(peer, 4, &bridge_tx) == 0 && bridge_tx != 0, "peer gets bridge");
        check(ipc::special_port_set(peer, 4, 0) == 0, "clear bridge special slot");

        uint32_t peer_rx = ipc::port_allocate(1);
        uint32_t peer_ns = ipc::port_allocate(1);
        uint32_t prev = 0;
        check(send_right(bridge_tx, peer_rx, 20 /*MAKE_SEND*/), "peer sends send right");
        check(ipc::port_request_notification(peer_rx, 70 /*NO_SENDERS*/, 1, peer_ns, 21 /*MAKE_SEND_ONCE*/, &prev) == 0,
              "peer arms NO_SENDERS");

        ipc::become_task(orig);
        uint32_t orig_send = 0;
        check(recv_right(bridge_rx, &orig_send) && ipc::port_mod_refs(orig_send, 0, +2) == 0,
              "orig receives send right and bumps to 3 urefs");
        check(ipc::port_destroy(orig, orig_send) == 0, "orig port_destroy send-only right succeeds");
        check(ipc::port_type(orig_send, &type) == 15, "orig send-only name invalid after port_destroy");

        ipc::become_task(peer);
        uint8_t nbuf[64] = {};
        uint32_t nsz = 0, nid = 0;
        check(ipc::receive_into(peer_ns, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                  nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 70),
              "dropping last send urefs via port_destroy fires peer NO_SENDERS");
        check(ipc::port_type(peer_rx, &type) == 0 && type == ipc::TYPE_RECEIVE,
              "peer receive right stays alive after sender port_destroy");

        // Dead-name notification armed on a send right -> PORT_DELETED on port_destroy.
        check(send_right(bridge_tx, peer_rx, 20 /*MAKE_SEND*/), "peer sends second send right");
        ipc::become_task(orig);
        uint32_t orig_dn = 0;
        uint32_t dn_rx = ipc::port_allocate(1);
        check(recv_right(bridge_rx, &orig_dn) &&
                  ipc::port_request_notification(orig_dn, 72 /*DEAD_NAME*/, 0, dn_rx, 21 /*MAKE_SEND_ONCE*/, &prev) == 0,
              "orig arms DEAD_NAME on send right");
        check(ipc::port_destroy(orig, orig_dn) == 0, "orig destroys send right with DEAD_NAME armed");
        uint32_t del_id = 0, del_name = 0;
        check(ipc::receive_into(dn_rx, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                  nsz >= 36 && (memcpy(&del_id, nbuf + 20, 4), memcpy(&del_name, nbuf + 32, 4),
                                del_id == 65 && del_name == orig_dn),
              "port_destroy delivers MACH_NOTIFY_PORT_DELETED for armed DEAD_NAME");
        check(ipc::port_destroy(orig, dn_rx) == 0, "cleanup dn_rx");

        // Send-once right: live port receives MACH_NOTIFY_SEND_ONCE; dead port cleans up safely.
        ipc::become_task(peer);
        check(send_right(bridge_tx, peer_rx, 21 /*MAKE_SEND_ONCE*/), "peer sends live send-once");
        uint32_t peer_die = ipc::port_allocate(1);
        check(send_right(bridge_tx, peer_die, 21 /*MAKE_SEND_ONCE*/), "peer sends send-once to dying port");
        ipc::become_task(orig);
        uint32_t orig_so = 0, orig_stale_so = 0;
        check(recv_right(bridge_rx, &orig_so) && recv_right(bridge_rx, &orig_stale_so),
              "orig receives live and stale send-once rights");
        check(ipc::port_destroy(orig, orig_so) == 0 && ipc::port_type(orig_so, &type) == 15,
              "orig destroys live send-once right");
        ipc::become_task(peer);
        check(ipc::receive_into(peer_rx, 2, reinterpret_cast<uint64_t>(nbuf), sizeof nbuf, &nsz) == 0 &&
                  nsz >= 24 && (memcpy(&nid, nbuf + 20, 4), nid == 71),
              "port_destroy send-once fires MACH_NOTIFY_SEND_ONCE");
        check(ipc::port_destroy(peer, peer_die) == 0, "peer destroys second port before stale send-once");
        uint32_t peer_target = ipc::port_allocate(1);

        ipc::become_task(orig);
        check(ipc::port_destroy(orig, orig_stale_so) == 0 && ipc::port_type(orig_stale_so, &type) == 15,
              "port_destroy stale send-once succeeds cleanly");
        // Cross-task port_destroy targeting peer's space.
        check(ipc::port_destroy(peer, peer_target, peer_pid) == 0, "cross-task port_destroy succeeds");
        ipc::become_task(peer);
        check(ipc::port_type(peer_target, &type) == 15, "cross-task destroyed name invalid in peer");
        check(ipc::port_destroy(peer, peer_ns) == 0 && ipc::port_destroy(peer, peer_rx) == 0 &&
                  ipc::port_destroy(peer, bridge_tx) == 0,
              "peer cleanup");

        ipc::become_task(orig);
        ipc::task_destroy(peer, peer_pid);
        check(ipc::port_destroy(peer, 0) == 16, "port_destroy dead task returns KERN_INVALID_TASK");
        check(ipc::port_destroy(orig, bridge_rx) == 0, "cleanup bridge_rx");
        check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
              "cross-task tests restore orig inuse");
      }
    }

    // 5. Port set: removes members and frees port set while preserving members and other sets.
    {
      uint32_t pset1 = ipc::port_allocate(3);
      uint32_t pset2 = ipc::port_allocate(3);
      uint32_t m1 = ipc::port_allocate(1);
      uint32_t m2 = ipc::port_allocate(1);
      check(ipc::port_insert_member(m1, pset1) == 0 && ipc::port_insert_member(m1, pset2) == 0 &&
                ipc::port_insert_member(m2, pset1) == 0,
            "populate port sets for port_destroy");
      check(ipc::port_destroy(orig, pset1) == 0, "port_destroy port set succeeds");
      check(ipc::port_type(pset1, &type) == 15, "destroyed port set name invalid");
      check(ipc::port_type(m1, &type) == 0 && type == ipc::TYPE_RECEIVE &&
                ipc::port_type(m2, &type) == 0 && type == ipc::TYPE_RECEIVE,
            "port set members survive port_destroy");
      check(ipc::port_extract_member(m1, pset2) == 0, "member remains in second port set");
      check(ipc::port_destroy(orig, pset2) == 0 && ipc::port_destroy(orig, m1) == 0 &&
                ipc::port_destroy(orig, m2) == 0,
            "cleanup port set test ports");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "port set port_destroy restores inuse");
    }

    // 6. Dead-name entry with multiple urefs removed in one call.
    {
      uint32_t dead = ipc::port_allocate(4);
      check(dead != 0 && ipc::port_mod_refs(dead, 4, +3) == 0, "create dead name with 4 urefs");
      check(ipc::port_destroy(orig, dead) == 0, "port_destroy dead name succeeds");
      check(ipc::port_type(dead, &type) == 15, "dead name invalid immediately after port_destroy");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "dead name port_destroy restores inuse");
    }

    // 7. Constructed unguarded port with send right inserted.
    {
      uint32_t flags = 0x10u /*MPO_INSERT_SEND_RIGHT*/;
      uint32_t gp = ipc::port_construct(reinterpret_cast<uint64_t>(&flags), 0);
      check(gp != 0 && ipc::port_destroy(orig, gp) == 0 && ipc::port_type(gp, &type) == 15,
            "port_destroy constructed unguarded port frees receive and send rights");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "constructed port_destroy restores inuse");
    }

    // 8. Handle kobject with multiple send urefs and fixed task/host ports.
    {
      uint32_t wk = ipc::kobject_port(mig::Kobj::kWorkInterval, 777);
      check(wk != 0 && ipc::port_mod_refs(wk, 0, +2) == 0 && ipc::port_destroy(orig, wk) == 0 &&
                ipc::kobject_of(wk) == mig::Kobj::kNone && ipc::port_type(wk, &type) == 15,
            "port_destroy handle kobject drops all send urefs and frees backing port");
      uint32_t task_refs = 0;
      check(ipc::port_get_refs(orig, ipc::kTaskName, 0, &task_refs) == 0 &&
                ipc::port_destroy(orig, ipc::kTaskName) == 20 &&
                ipc::port_get_refs(orig, ipc::kTaskName, 0, &refs) == 0 && refs == task_refs &&
                ipc::kobject_of(ipc::kTaskName) == mig::Kobj::kTask,
            "port_destroy on pinned task self port returns KERN_INVALID_CAPABILITY");
      check(ipc::port_mod_refs(ipc::kHostName, 0, +2) == 0 &&
                ipc::port_destroy(orig, ipc::kHostName) == 0 &&
                ipc::port_get_refs(orig, ipc::kHostName, 0, &refs) == 0 && refs == 1 &&
                ipc::kobject_of(ipc::kHostName) == mig::Kobj::kHost,
            "port_destroy on fixed host port clamps extra urefs and keeps fixed entry");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "handle and fixed port tests restore inuse");
    }

    // 9. Churn > kMaxPorts (65,536) allocate + port_destroy cycles to prove zero port leaks.
    {
      bool churn_ok = true;
      for (int i = 0; i < 66000; ++i) {
        uint32_t p = ipc::port_allocate(1);
        if (!p || ipc::port_destroy(orig, p) != 0) {
          churn_ok = false;
          break;
        }
      }
      check(churn_ok, "66000 allocate+port_destroy cycles without exhausting port table");
      check(ipc::port_space_basic_info(orig, tsz, inuse) && inuse == base_inuse,
            "66000 port_destroy churn leaves zero leaked namespace entries");
    }
  }

  if (failures) {
    fprintf(stderr, "msgtest: %d failed\n", failures);
    return 1;
  }
  printf("msgtest: all ok\n");
  return 0;
}
