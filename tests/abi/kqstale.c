// SPDX-License-Identifier: GPL-3.0-or-later

// A level-triggered EVFILT_READ reports what the socket holds when the events are collected,
// not what it held when it last became readable: data drained by read() before kevent()
// leaves nothing to report (XNU's filt_soread looks at the socket buffer again). libinfo's
// mDNSResponder searches depend on it: a sibling thread reads the shared connection, and a
// stale event sends this one into a read that blocks until the daemon gives up (30 s).

#include <sys/event.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>

#include "abi.h"

#define PAIRS 200

static int pairs[PAIRS][2];

static void settle(void) {
  struct timespec ms = {0, 50 * 1000 * 1000};
  nanosleep(&ms, NULL);
}

static void drain(int fd) {
  char buf[64];
  while (recv(fd, buf, sizeof buf, MSG_DONTWAIT) > 0) {}
}

// One pair, a write that was drained before the queue was asked, then another write.
static void single(void) {
  int sv[2];
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  int q = kqueue();
  struct timespec now = {0};
  struct kevent ev;
  EV_SET(&ev, sv[0], EVFILT_READ, EV_ADD, 0, 0, NULL);
  kevent(q, &ev, 1, NULL, 0, &now);
  write(sv[1], "x", 1);
  settle();
  drain(sv[0]);
  int drained = kevent(q, NULL, 0, &ev, 1, &now);
  write(sv[1], "yz", 2);
  settle();
  int again = kevent(q, NULL, 0, &ev, 1, &now);
  REC("drained then written", "events %d then %d data %ld", drained, again, again == 1 ? (long)ev.data : -1L);
  close(q);
  close(sv[0]);
  close(sv[1]);
}

// Many readable pairs, all but one drained: the one still readable is reported, wherever
// the drained ones stand in the queue.
static void many(const char* key, int keep) {
  int q = kqueue();
  struct timespec now = {0};
  struct kevent ev;
  for (int i = 0; i < PAIRS; ++i) {
    EV_SET(&ev, pairs[i][0], EVFILT_READ, EV_ADD, 0, 0, (void*)(long)i);
    kevent(q, &ev, 1, NULL, 0, &now);
    write(pairs[i][1], "x", 1);
  }
  settle();
  for (int i = 0; i < PAIRS; ++i)
    if (i != keep) drain(pairs[i][0]);
  struct kevent out[8];
  int n = kevent(q, NULL, 0, out, 8, &now);
  REC(key, "events %d pair %ld", n, n == 1 ? (long)out[0].udata : -1L);
  drain(pairs[keep][0]);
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
