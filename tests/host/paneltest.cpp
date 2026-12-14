// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the panel link in kernel/hostlink.cpp (built for Android, run on the device
// or an arm64 Linux runner via scripts/test-host.sh):
// 1. A server that wrote a token: the file is 32 bytes and 0600, a client saying it is served,
//    one saying another token or a part of one has its connection ended, and one that says no
//    hello at all (tools/panel.py) is served.
// 2. A server without a token: it writes no file and serves a hello as it comes.
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cstring>

#include "../../kernel/battery.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/sensors.h"
#include "../../kernel/wifi.h"

namespace idroid {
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
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace battery {
void report(const Report&) {}
}  // namespace battery
namespace wifi {
void report(const Report&) {}
}  // namespace wifi
namespace sensors {
void report_location(const Report&) {}
}  // namespace sensors
}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool cond, const char* msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    ++failures;
  }
}

// The panel's power record, which a served client gets at once.
static void read_power(int fd, const char* msg) {
  uint32_t hdr[4] = {};
  ssize_t got = 0;
  while (static_cast<size_t>(got) < sizeof hdr) {
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, 2000) <= 0) break;
    ssize_t r = recv(fd, reinterpret_cast<char*>(hdr) + got, sizeof hdr - static_cast<size_t>(got), 0);
    if (r <= 0) break;
    got += r;
  }
  check(got == static_cast<ssize_t>(sizeof hdr) && hdr[0] == 0x57504449 && hdr[1] == 1, msg);
}

static int connect_panel(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) fatal("paneltest: socket failed");
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(static_cast<uint16_t>(port));
  inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
  if (connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) fatal("paneltest: connect failed");
  return fd;
}

static void say(int fd, const uint32_t* words, size_t n) {
  size_t left = n * sizeof(uint32_t);
  char* at = const_cast<char*>(reinterpret_cast<const char*>(words));
  while (left > 0) {
    ssize_t r = send(fd, at, left, 0);
    if (r <= 0) break;
    left -= static_cast<size_t>(r);
    at += r;
  }
}

// Ends a connection whose hello is not the token's: the server closes it and says nothing.
// Ends a connection the server did not serve: it closes it, and says nothing. Where the client
// had sent bytes the server did not read, the close is a reset, so recv fails rather than ending.
static void expect_closed(int fd, const char* msg) {
  pollfd p{fd, POLLIN, 0};
  if (poll(&p, 1, 2000) <= 0) {
    check(false, msg);
    return;
  }
  char buf[64];
  ssize_t r = recv(fd, buf, sizeof buf, 0);
  check(r == 0 || (r < 0 && (errno == ECONNRESET || errno == ENOTCONN)), msg);
}

static void test_token_server(const char* path) {
  unlink(path);
  hostlink::g_port = 27099;
  hostlink::g_token_file = path;
  hostlink::start();
  usleep(300 * 1000);  // the listener comes up on its own thread

  struct stat st{};
  check(stat(path, &st) == 0 && st.st_size == static_cast<off_t>(hostlink::kTokenBytes) &&
            (st.st_mode & 0777) == 0600,
        "the token file is 32 bytes at mode 0600");
  uint8_t token[hostlink::kTokenBytes] = {};
  int tf = open(path, O_RDONLY);
  check(tf >= 0 && read(tf, token, sizeof token) == static_cast<ssize_t>(sizeof token),
        "the token file's 32 bytes can be read");
  if (tf >= 0) close(tf);

  int fd = connect_panel(27099);
  uint32_t hello[9] = {0x4c484449};
  memcpy(hello + 1, token, sizeof token);
  say(fd, hello, 9);
  read_power(fd, "a client saying the token is served its power");
  close(fd);

  fd = connect_panel(27099);
  uint32_t other[9] = {0x4c484449};
  memset(other + 1, 0xaa, sizeof token);
  say(fd, other, 9);
  expect_closed(fd, "a client saying another token has its connection ended");
  close(fd);

  fd = connect_panel(27099);
  uint32_t part[3] = {0x4c484449};
  memcpy(part + 1, token, 8);
  say(fd, part, 3);
  shutdown(fd, SHUT_WR);  // its hello stops short: the server's read of the token fails
  expect_closed(fd, "a client whose hello stops short has its connection ended");
  close(fd);

  // The hello's span is one: a client that is silent for 900 ms of it, says its magic near the
  // end of the span, then stalls, is ended at the end of that span rather than one span later
  // for its token.
  fd = connect_panel(27099);
  struct timespec t0{}, t1{};
  clock_gettime(CLOCK_MONOTONIC, &t0);
  usleep(900 * 1000);
  uint32_t late[1] = {0x4c484449};
  say(fd, late, 1);
  pollfd p{fd, POLLIN, 0};
  int pr = poll(&p, 1, 1500);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  long long took = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
  check(pr > 0 && took < 1300, "a client that stalls after its hello's magic is ended within the hello's own span");
  close(fd);

  // A server that has a token serves no client that does not say it: one that sends nothing is
  // ended once its hello is waited for, and one whose first record is not a hello likewise.
  fd = connect_panel(27099);
  expect_closed(fd, "a server with a token ends a client that says no hello");
  close(fd);

  fd = connect_panel(27099);
  uint32_t touch[5] = {0x43544449, 0, 0};  // 'IDTC': not a hello
  say(fd, touch, 5);
  expect_closed(fd, "a server with a token ends a client whose first record is not a hello");
  close(fd);
}

// The tokenless server: no file, and a hello is taken as it comes. Its own process, since the
// link starts once per process.
// Stays open: nothing comes and nothing ends it.
static void expect_open(int fd, const char* msg) {
  pollfd p{fd, POLLIN, 0};
  int pr = poll(&p, 1, 500);
  check(pr == 0, msg);
}

static void test_tokenless_server() {
  hostlink::g_token_file = nullptr;
  hostlink::g_port = 27098;
  hostlink::start();
  usleep(300 * 1000);
  uint32_t hello[9] = {0x4c484449};
  memset(hello + 1, 0xbb, hostlink::kTokenBytes);
  int fd = connect_panel(27098);
  say(fd, hello, 9);
  read_power(fd, "a server without a token serves a client saying a hello");
  // Its hello carries no input: it is not read as records, so the connection is not ended.
  expect_open(fd, "a server without a token leaves a hello's bytes out of its input records");
  // A hello takes exactly its own 36 bytes, so a second one behind it is left whole rather than
  // broken into records that end the connection.
  say(fd, hello, 9);
  expect_open(fd, "a hello leaves the bytes behind it to their own records");
  close(fd);
  // A server without a token serves as before: its first message goes to a client that sends
  // nothing (Kernel.panelAnswers, tools/panel.py wait for it).
  fd = connect_panel(27098);
  read_power(fd, "a server without a token serves a client that sends nothing its power at once");
  close(fd);
}

// Told a token file it cannot write: the link ends rather than serve what any program sends.
// Its own process, since the link starts once per process.
static void test_token_that_cannot_be_written() {
  hostlink::g_token_file = "/idroid-no-such-dir/panel.token";
  hostlink::g_port = 27097;
  hostlink::start();
  usleep(300 * 1000);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) fatal("paneltest: socket failed");
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(27097);
  inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
  int r = connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
  check(r != 0 && errno == ECONNREFUSED, "a system that cannot write its token serves no panel link");
  close(fd);
}

int main(int argc, char** argv) {
  // A directory both a phone's shell and a Linux runner can write, as the other host tests take.
  const char* dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  static char path[256];
  snprintf(path, sizeof path, "%s/idroid-panel-test.token", dir);
  shm::init();
  pid_t tokenless = fork();
  if (tokenless < 0) fatal("paneltest: fork failed");
  if (tokenless == 0) {
    test_tokenless_server();
    _exit(failures != 0 ? 1 : 0);
  }
  pid_t unbound = fork();
  if (unbound < 0) fatal("paneltest: fork failed");
  if (unbound == 0) {
    test_token_that_cannot_be_written();
    _exit(failures != 0 ? 1 : 0);
  }
  test_token_server(path);
  int status = 0;
  waitpid(tokenless, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the tokenless server serves its clients");
  waitpid(unbound, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a system that cannot write its token ends its link");
  if (failures != 0) {
    fprintf(stderr, "%d paneltest failure(s)\n", failures);
    return 1;
  }
  printf("paneltest: ok\n");
  return 0;
}
