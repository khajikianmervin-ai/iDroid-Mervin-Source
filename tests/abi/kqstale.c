// SPDX-License-Identifier: GPL-3.0-or-later

// A level-triggered EVFILT_READ reports what the socket holds when the events are collected,
// not what it held when it last became readable: data drained by read() before kevent()
// leaves nothing to report (XNU's filt_soread looks at the socket buffer again). libinfo's
// mDNSResponder searches depend on it: a sibling thread reads the shared connection, and a
// stale event sends this one into a read that blocks until the daemon gives up (30 s).
//
// The watch under test must have become active before its socket is drained, or the drain
// says nothing about stale events. XNU activates it in the write itself; ikernel does so
// later, on a host epoll thread. So each socket is also watched by a second queue, with
// EV_ONESHOT, and that observer is waited for before draining. Both knotes share ikernel's
// one EPOLLONESHOT registration per descriptor (only a persistent EV_CLEAR watch gets an
// edge registration of its own), and the epoll thread activates every knote on the
// descriptor in the one pass, under the kevent lock: once the observer reports, the watch
// under test is active too. The queue under test is never collected before the drain (a
// delivered level watch is armed again and reactivated later, by that thread), so the
// zero-timeout kevent after it finds an active knote on a drained socket, which is the stale
// path. What becomes readable later is waited for, with a bounded timeout.

#include <sys/event.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>

#include "abi.h"

#define PAIRS 200

static int pairs[PAIRS][2];
static const struct timespec now = {0, 0};
static const struct timespec patience = {5, 0};

static void watch(int q, int fd, unsigned short flags, long udata) {
  struct kevent ev;
  EV_SET(&ev, fd, EVFILT_READ, EV_ADD | flags, 0, 0, (void*)udata);
  kevent(q, &ev, 1, NULL, 0, &now);
}

// How many of the observer's n one-shot watches reported (each once), waiting for them.
static int observe(int observer, int n) {
  int seen = 0;
  struct kevent out[16];
  while (seen < n) {
    int got = kevent(observer, NULL, 0, out, 16, &patience);
    if (got <= 0) break;
    seen += got;
  }
  return seen;
}

static void drain(int fd) {
  char buf[64];
  while (recv(fd, buf, sizeof buf, MSG_DONTWAIT) > 0) {}
}

// One pair, a write that was drained before the queue was asked, then another write.
static void single(void) {
  int sv[2];
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  int q = kqueue(), observer = kqueue();
  watch(q, sv[0], 0, 0);
  watch(observer, sv[0], EV_ONESHOT, 0);
  write(sv[1], "x", 1);
  int seen = observe(observer, 1);
  drain(sv[0]);
  struct kevent ev;
  int drained = kevent(q, NULL, 0, &ev, 1, &now);
  write(sv[1], "yz", 2);
  int again = kevent(q, NULL, 0, &ev, 1, &patience);
  REC("drained then written", "seen %d events %d then %d data %ld", seen, drained, again,
      again == 1 ? (long)ev.data : -1L);
  close(observer);
  close(q);
  close(sv[0]);
  close(sv[1]);
}

// Many readable pairs, all but one drained: the one still readable is reported, wherever
// the drained ones stand in the queue (ikernel looks at 128 at a time).
static void many(const char* key, int keep) {
  int q = kqueue(), observer = kqueue();
  for (int i = 0; i < PAIRS; ++i) {
    watch(q, pairs[i][0], 0, i);
    watch(observer, pairs[i][0], EV_ONESHOT, i);
    write(pairs[i][1], "x", 1);
  }
  int seen = observe(observer, PAIRS);
  for (int i = 0; i < PAIRS; ++i)
    if (i != keep) drain(pairs[i][0]);
  struct kevent out[8];
  int n = kevent(q, NULL, 0, out, 8, &now);
  REC(key, "seen %d events %d pair %ld", seen, n, n == 1 ? (long)out[0].udata : -1L);
  drain(pairs[keep][0]);
  close(observer);
  close(q);
}

int main(void) {
  struct rlimit rl;
  getrlimit(RLIMIT_NOFILE, &rl);
  if (rl.rlim_cur < 4 * PAIRS) {
    rl.rlim_cur = 4 * PAIRS;
    setrlimit(RLIMIT_NOFILE, &rl);
  }
  single();
  for (int i = 0; i < PAIRS; ++i) socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[i]);
  many("first kept", 0);
  many("last kept", PAIRS - 1);
  ABI_END();
  return 0;
}
