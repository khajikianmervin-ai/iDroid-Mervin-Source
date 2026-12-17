// SPDX-License-Identifier: GPL-3.0-or-later
// A descriptor filter without EV_CLEAR tells the descriptor's state at the call: an event
// taken and not read is there for a call that does not wait, and is gone once it is read.
#include <assert.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
  int s[2], q = kqueue();
  char c;
  assert(q >= 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
  struct kevent change, event;
  struct timespec wait = {1, 0}, none = {0, 0};
  EV_SET(&change, s[0], EVFILT_READ, EV_ADD, 0, 0, NULL);
  assert(kevent(q, &change, 1, NULL, 0, NULL) == 0);
  assert(kevent(q, NULL, 0, &event, 1, &none) == 0);
  for (int i = 0; i < 2000; ++i) {
    assert(write(s[1], "xy", 2) == 2);
    assert(kevent(q, NULL, 0, &event, 1, i % 2 ? &wait : &none) == 1);
    assert(event.ident == s[0] && event.filter == EVFILT_READ && event.data == 2);
    // Still there, as often as it is asked.
    assert(kevent(q, NULL, 0, &event, 1, &none) == 1 && event.data == 2);
    assert(read(s[0], &c, 1) == 1);
    assert(kevent(q, NULL, 0, &event, 1, &none) == 1 && event.data == 1);
    assert(read(s[0], &c, 1) == 1);
    assert(kevent(q, NULL, 0, &event, 1, &none) == 0);
  }
  // The end of the stream stays, too.
  close(s[1]);
  assert(kevent(q, NULL, 0, &event, 1, &wait) == 1 && (event.flags & EV_EOF));
  assert(kevent(q, NULL, 0, &event, 1, &none) == 1 && (event.flags & EV_EOF));
  // One-shot and dispatch watches are told once.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0 && write(s[1], "x", 1) == 1);
  EV_SET(&change, s[0], EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, NULL);
  close(q);
  q = kqueue();
  assert(kevent(q, &change, 1, &event, 1, &none) == 1);
  assert(kevent(q, NULL, 0, &event, 1, &none) == 0);
  EV_SET(&change, s[0], EVFILT_READ, EV_ADD | EV_DISPATCH, 0, 0, NULL);
  assert(kevent(q, &change, 1, &event, 1, &none) == 1);
  assert(kevent(q, NULL, 0, &event, 1, &none) == 0);
  EV_SET(&change, s[0], EVFILT_READ, EV_ENABLE, 0, 0, NULL);
  assert(kevent(q, &change, 1, &event, 1, &none) == 1);
  puts("done");
  return 0;
}
