// SPDX-License-Identifier: GPL-3.0-or-later
#include <sys/event.h>

#include "abi.h"

static void check(const char *key, unsigned units, long value, int flags) {
  int q = kqueue();
  struct timespec wait = {1, 0};
  struct kevent change, event = {0};
  EV_SET(&change, 1, EVFILT_TIMER, EV_ADD | flags, units, value, NULL);
  int n = kevent(q, &change, 1, &event, 1, &wait);
  REC(key, "events %d error %ld clear %d oneshot %d", n,
      event.flags & EV_ERROR ? (long)event.data : 0L,
      !!(event.flags & EV_CLEAR), !!(event.flags & EV_ONESHOT));
  close(q);
}

int main(void) {
  check("two units", NOTE_SECONDS | NOTE_USECONDS, 1, EV_ONESHOT);
  check("mixed clock units", NOTE_MACHTIME | NOTE_NSECONDS, 1, EV_ONESHOT);
  check("negative delay", 0, -1, EV_ONESHOT);
  check("zero delay", 0, 0, EV_ONESHOT);
  check("past absolute date", NOTE_ABSOLUTE | NOTE_SECONDS, 1, 0);
  check("interval", 0, 10, 0);
  ABI_END();
  return 0;
}
