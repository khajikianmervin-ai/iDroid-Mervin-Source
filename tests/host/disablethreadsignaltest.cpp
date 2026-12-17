// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of __disable_threadsignal (syscall 331, kernel/signals.h).
//
// A thread that took the call takes no guest signal at all: its blocked mask and its suspend count
// are left alone, and what it held goes onward under each signal's own number -- Linux then picks
// another thread of the process for it. The production paths run here with real threads made by
// thread_prepare and real signal delivery, each scenario on its own signal and its own receiver, so
// that no scenario disturbs another:
//   1. a mask holding two distinct signals hands both onward, and neither one is dropped;
//   2. a peer sleeping in guest_sigsuspend wakes for a signal handed onward from such a thread;
//   3. a thread that took the call holds every deliverable signal while it waits, so a signal
//      handed onward reaches an active peer instead of it;
//   4. a SIGCHLD a child really sent, held by a thread that then took the call, keeps the child's
//      PID and exit status through the handoff instead of the self-sent SI_USER a re-send carries,
//      and is taken exactly once.
// The rest checks what the transition does to a thread itself, and that the reset a handed-out
// block gets cannot leave its next thread unable to receive signals.
//   scripts/test-host.sh (links the kernel's own files, as tests/host/workqtest.cpp does)
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/darwin.h"
#include "../../kernel/proc.h"
#include "../../kernel/signals.h"

namespace idroid {
char g_exe_path[1024];  // the test replaces kernel/main.cpp
}

// The kernel's own process-wide handler (kernel/signals.cpp): it queues what it received, and for
// a signal handed onward it keeps the siginfo and sender already standing rather than its own.
extern "C" void idroid_signal_dispatch(int sig, siginfo_t* si, void* ctx);

using idroid::ThreadHost;
using idroid::all_deliverable_darwin_mask;
using idroid::guest_disable_threadsignal;
using idroid::guest_disable_threadsignal_stop;
using idroid::guest_signal_takes;
using idroid::guest_signals_off;
using idroid::guest_signals_set_mask;
using idroid::guest_sigsuspend;
using idroid::guest_thread_signals_reset;
using idroid::thread_prepare;
using idroid::thread_retire;
using idroid::proc::darwin_signal_to_linux;

namespace {

// The signals this test moves about, each with its own Darwin number.
constexpr int kDAlrm = 14, kDTerm = 15, kDChild = 20, kDUser1 = 30, kDUser2 = 31;
const uint32_t kAll = all_deliverable_darwin_mask();

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

constexpr uint32_t bit(int dsig) { return 1u << (dsig - 1); }

// A block as thread_prepare leaves it: zeroed below fast_q, with the fields it sets.
ThreadHost prepare() {
  ThreadHost th{};
  th.magic = ThreadHost::kMagic;
  th.guest_sigmask = 0x4;  // whatever the thread had blocked
  th.suspend_count = 1;
  return th;
}

// What each host signal carried when it arrived here, and on which thread.
std::atomic<int> g_seen[64];
std::atomic<int> g_seen_pid[64];
std::atomic<int> g_seen_status[64];
std::atomic<int> g_seen_tid[64];

void handler(int sig, siginfo_t* si, void* ctx) {
  if (sig >= 0 && sig < 64) {
    g_seen[sig].fetch_add(1, std::memory_order_relaxed);
    g_seen_tid[sig].store(static_cast<int>(syscall(SYS_gettid)), std::memory_order_relaxed);
    if (si) {
      g_seen_pid[sig].store(si->si_pid, std::memory_order_relaxed);
      g_seen_status[sig].store(si->si_status, std::memory_order_relaxed);
    }
  }
  idroid_signal_dispatch(sig, si, ctx);
}

bool install_for(int dsig) {
  const int lsig = darwin_signal_to_linux(dsig);
  if (lsig <= 0 || lsig >= 64) return false;
  struct sigaction sa{};
  sa.sa_sigaction = handler;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  return sigaction(lsig, &sa, nullptr) == 0;
}

// Waits, up to a second, for a signal to arrive here.
bool seen(int lsig, int by) {
  for (int i = 0; i < 100; ++i) {
    if (g_seen[lsig].load(std::memory_order_acquire) >= by) return true;
    usleep(10000);
  }
  return g_seen[lsig].load(std::memory_order_acquire) >= by;
}

// Waits, up to two seconds, for a flag a thread publishes.
bool wait_flag(std::atomic<bool>& flag) {
  for (int i = 0; i < 200; ++i) {
    if (flag.load(std::memory_order_acquire)) return true;
    usleep(10000);
  }
  return flag.load(std::memory_order_acquire);
}

// A thread that takes signals and waits in guest_sigsuspend: it unblocks only the signals of its
// scenario, so no other scenario's signal can reach it.
struct Waiter {
  ThreadHost* th = nullptr;
  int32_t tid = 0;
  uint32_t dmask = 0;
  std::atomic<bool> ready{false};
  std::atomic<bool> go{false};
  std::atomic<int> result{-1};
};

void* waiter_thread(void* arg) {
  Waiter* w = static_cast<Waiter*>(arg);
  ThreadHost* th = thread_prepare();
  w->th = th;
  w->tid = th->host_tid;
  guest_signals_set_mask(th, w->dmask);
  w->ready.store(true, std::memory_order_release);
  while (!w->go.load(std::memory_order_acquire)) usleep(2000);
  w->result.store(guest_sigsuspend(th, w->dmask), std::memory_order_release);
  thread_retire();
  return nullptr;
}

// A thread that took the call and then waits: it holds every deliverable signal, so it takes
// nothing a guest can catch and its wait stands until the process ends.
struct Stopped {
  ThreadHost* th = nullptr;
  int32_t tid = 0;
  std::atomic<bool> ready{false};
  std::atomic<int> result{-1};
};

void* stopped_thread(void* arg) {
  Stopped* s = static_cast<Stopped*>(arg);
  ThreadHost* th = thread_prepare();
  s->th = th;
  s->tid = th->host_tid;
  guest_signals_set_mask(th, kAll);
  guest_disable_threadsignal(th);
  s->ready.store(true, std::memory_order_release);
  s->result.store(guest_sigsuspend(th, kAll), std::memory_order_release);
  thread_retire();
  return nullptr;
}

// A thread that takes only SIGCHLD: the child's SIGCHLD reaches it and no other signal does. Then
// it takes the call and hands what it holds onward.
struct Carrier {
  ThreadHost* th = nullptr;
  std::atomic<bool> ready{false};
  std::atomic<bool> go{false};
  std::atomic<bool> handed{false};
};

void* carrier_thread(void* arg) {
  Carrier* c = static_cast<Carrier*>(arg);
  ThreadHost* th = thread_prepare();
  c->th = th;
  guest_signals_set_mask(th, kAll & ~bit(kDChild));
  c->ready.store(true, std::memory_order_release);
  while (!c->go.load(std::memory_order_acquire)) usleep(2000);
  guest_disable_threadsignal_stop(th);
  c->handed.store(true, std::memory_order_release);
  thread_retire();
  return nullptr;
}

// A thread that takes every signal, so a signal handed onward from elsewhere reaches it.
struct Listener {
  ThreadHost* th = nullptr;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
};

void* listener_thread(void* arg) {
  Listener* l = static_cast<Listener*>(arg);
  ThreadHost* th = thread_prepare();
  l->th = th;
  guest_signals_set_mask(th, 0);
  l->ready.store(true, std::memory_order_release);
  while (!l->stop.load(std::memory_order_acquire)) usleep(1000);
  thread_retire();
  return nullptr;
}

}  // namespace

int main() {
  const int l_alrm = darwin_signal_to_linux(kDAlrm);
  const int l_term = darwin_signal_to_linux(kDTerm);
  const int l_chld = darwin_signal_to_linux(kDChild);
  const int l_usr1 = darwin_signal_to_linux(kDUser1);
  const int l_usr2 = darwin_signal_to_linux(kDUser2);
  check(l_alrm > 0 && l_term > 0 && l_chld > 0 && l_usr1 > 0 && l_usr2 > 0,
        "every signal the test moves maps to a host signal");
  check(install_for(kDAlrm) && install_for(kDTerm) && install_for(kDChild) && install_for(kDUser1) &&
            install_for(kDUser2),
        "the kernel's handler stands for the signals the test moves");

  // Every thread of this process inherits this closed mask, so no thread takes another one's
  // signal by accident and each scenario's receiver unblocks only what it looks for.
  sigset_t test_sigs{};
  sigemptyset(&test_sigs);
  const int test_lsig[] = {l_alrm, l_term, l_chld, l_usr1, l_usr2};
  for (int lsig : test_lsig) sigaddset(&test_sigs, lsig);
  check(pthread_sigmask(SIG_BLOCK, &test_sigs, nullptr) == 0,
        "the test's signals are blocked here before any thread is made");

  // --- what the transition does to a thread ---

  ThreadHost th = prepare();
  check(guest_signal_takes(&th), "a prepared thread takes signals");

  const uint32_t held = bit(kDAlrm) | bit(kDTerm);
  th.pending_sigs = held;
  const uint32_t drained = guest_disable_threadsignal(&th);
  check(drained == held, "the transition hands back every bit the thread held");
  check(guest_signals_off(&th), "the thread no longer takes signals");
  check(th.pending_sigs == 0, "nothing is left pending on a thread that takes no more signals");
  check(th.guest_sigmask == 0x4 && th.suspend_count == 1,
        "its blocked mask and its suspend count are left as they were");
  check(guest_disable_threadsignal(&th) == 0 && guest_signals_off(&th),
        "calling it twice leaves the thread off without handing back anything twice");

  bool every_deliverable = true;
  uint32_t expected = 0;
  for (int dsig : idroid::kDeliverableDarwinSigs) {
    if (!(kAll & (1u << (dsig - 1)))) every_deliverable = false;
    expected |= 1u << (dsig - 1);
  }
  check(every_deliverable, "the mask covers every signal a guest can catch");
  check(kAll == expected, "the mask holds exactly one bit per signal a guest can catch");
  check(kAll != 0, "the mask is not empty");

  ThreadHost peer2 = prepare();
  check(!guest_signal_takes(&th) && guest_signal_takes(&peer2),
        "a disabled thread takes no signal while a peer of it still does");

  guest_disable_threadsignal(nullptr);
  check(!guest_signals_off(nullptr), "a null thread is not off and the call does nothing");

  ThreadHost reused = prepare();
  reused.pending_sigs = bit(13);
  guest_disable_threadsignal(&reused);
  guest_thread_signals_reset(&reused);
  check(guest_signal_takes(&reused), "a block handed out again takes signals");
  check(reused.pending_sigs == 0, "nothing is left pending for the thread that takes the block");
  check(reused.guest_sigmask == 0x4 && reused.suspend_count == 1,
        "the reset leaves the mask and the suspend count it came with alone");
  check(sizeof(ThreadHost) <= ThreadHost::kAltStackOffset,
        "the block still fits below the alternate signal stack");

  // --- 1. two distinct signals both go onward under their own numbers ---

  Listener listen{};
  pthread_t listen_t;
  check(pthread_create(&listen_t, nullptr, listener_thread, &listen) == 0, "the listening thread starts");
  check(wait_flag(listen.ready), "the listening thread is ready with its block");

  ThreadHost dying = prepare();
  dying.pending_sigs = bit(kDUser1) | bit(kDUser2);
  guest_disable_threadsignal_stop(&dying);
  check(dying.pending_sigs == 0, "what the thread held is handed onward rather than left on it");
  check(seen(l_usr1, 1) && seen(l_usr2, 1),
        "both signals a disabled thread held reach a thread of the process, and neither is dropped");
  check((__atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE) & (bit(kDUser1) | bit(kDUser2))) ==
            (bit(kDUser1) | bit(kDUser2)),
        "both stand pending for a thread to take");

  listen.stop.store(true, std::memory_order_release);
  pthread_join(listen_t, nullptr);

  // --- 2. a peer waiting in guest_sigsuspend wakes for a signal handed onward ---

  __atomic_store_n(&g_pending_guest_sigs, 0, __ATOMIC_RELEASE);
  Waiter peer{};
  peer.dmask = kAll & ~bit(kDAlrm);  // it unblocks only SIGALRM
  pthread_t peer_t;
  check(pthread_create(&peer_t, nullptr, waiter_thread, &peer) == 0, "the waiting peer starts");
  check(wait_flag(peer.ready), "the waiting peer has its block and mask before the signal is sent");
  peer.go.store(true, std::memory_order_release);
  ThreadHost other = prepare();
  other.pending_sigs = bit(kDAlrm);
  guest_disable_threadsignal_stop(&other);
  pthread_join(peer_t, nullptr);
  check(peer.result.load(std::memory_order_acquire) == idroid::darwin::EINTR_,
        "a peer waiting in guest_sigsuspend wakes for a signal handed onward from a disabled thread");

  // --- 3. a thread that took the call holds every signal while it waits ---

  __atomic_store_n(&g_pending_guest_sigs, 0, __ATOMIC_RELEASE);
  Stopped stopped{};
  Waiter active{};
  active.dmask = kAll & ~bit(kDTerm);  // it unblocks only SIGTERM
  pthread_t stopped_t, active_t;
  check(pthread_create(&stopped_t, nullptr, stopped_thread, &stopped) == 0, "the disabled thread starts");
  check(wait_flag(stopped.ready), "the disabled thread took the call before the signal is sent");
  check(pthread_create(&active_t, nullptr, waiter_thread, &active) == 0, "the active peer starts");
  check(wait_flag(active.ready), "the active peer has its block and mask before the signal is sent");
  active.go.store(true, std::memory_order_release);
  ThreadHost sender = prepare();
  sender.pending_sigs = bit(kDTerm);
  guest_disable_threadsignal_stop(&sender);
  check(seen(l_term, 1), "the signal handed onward reaches a thread of the process");
  check(g_seen_tid[l_term].load(std::memory_order_relaxed) == active.tid,
        "that signal lands on the active peer, whose mask leaves it unblocked");
  check(guest_signals_off(stopped.th), "the thread that took the call takes no signal");
  check(stopped.th->pending_sigs == 0 && stopped.th->guest_sigmask == kAll,
        "its mask and its pending bits are left as they were while it waits");
  pthread_join(active_t, nullptr);
  check(active.result.load(std::memory_order_acquire) == idroid::darwin::EINTR_,
        "the active peer wakes for the signal handed onward");
  check(stopped.result.load(std::memory_order_acquire) == -1,
        "the disabled thread's wait stands: nothing a guest can catch ends it");

  // --- 4. a SIGCHLD a child really sent keeps its PID and status through the handoff ---

  pid_t child = fork();
  int child_pid = -1, child_status = -1;
  if (child == 0) {
    _exit(7);
  } else if (child > 0) {
    int st = 0;
    waitpid(child, &st, 0);
    child_pid = child;
    child_status = WEXITSTATUS(st);
  }
  check(child_pid > 0 && child_status == 7, "the child ran and its exit status is known");

  Carrier carrier{};
  pthread_t carrier_t;
  check(pthread_create(&carrier_t, nullptr, carrier_thread, &carrier) == 0, "the carrier thread starts");
  check(wait_flag(carrier.ready), "the carrier has its block before the child's SIGCHLD arrives");
  bool held_child = false;
  for (int i = 0; i < 200 && !held_child; ++i) {
    held_child = (carrier.th &&
                 (__atomic_load_n(&carrier.th->pending_sigs, __ATOMIC_ACQUIRE) & bit(kDChild)) != 0);
    if (!held_child) usleep(10000);
  }
  check(held_child, "the child's SIGCHLD stands on the thread that took it, with its own siginfo");
  const int child_seen = g_seen[l_chld].load(std::memory_order_relaxed);

  Waiter recv{};
  recv.dmask = kAll & ~bit(kDChild);  // it unblocks only SIGCHLD
  pthread_t recv_t;
  check(pthread_create(&recv_t, nullptr, waiter_thread, &recv) == 0, "the receiver starts");
  check(wait_flag(recv.ready), "the receiver has its block and mask before the signal is handed");
  recv.go.store(true, std::memory_order_release);
  carrier.go.store(true, std::memory_order_release);
  check(wait_flag(carrier.handed), "the carrier took the call and handed what it held onward");
  pthread_join(recv_t, nullptr);
  check(recv.result.load(std::memory_order_acquire) == idroid::darwin::EINTR_,
        "the receiver wakes for the SIGCHLD handed onward");
  check(g_seen[l_chld].load(std::memory_order_relaxed) == child_seen + 1 &&
            g_seen_tid[l_chld].load(std::memory_order_relaxed) == recv.tid,
        "the SIGCHLD reaches the receiver once more, on that thread alone");
  check(g_pending_siginfo[kDChild].si_code == CLD_EXITED &&
            g_pending_siginfo[kDChild].si_pid == child_pid &&
            (g_pending_siginfo[kDChild].si_status >> 8) == child_status &&
            g_pending_sender_pid[kDChild] == child_pid,
        "the receiver reads the child's PID and exit status, not its own re-send");
  check(!g_forwarded[kDChild].valid.load(std::memory_order_acquire),
        "what the handoff left standing is consumed exactly once, not again by the next signal");
  check((__atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE) & bit(kDChild)) != 0,
        "the SIGCHLD stands pending for a thread to take");
  pthread_join(carrier_t, nullptr);

  if (failures) return 1;
  printf("all disablethreadsignaltest checks passed\n");
  return 0;
}
