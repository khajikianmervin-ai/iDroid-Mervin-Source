// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of spawn::apply_file_actions (built for Android, run on the device): what
// posix_spawn's file actions do to the descriptor table, and which descriptors
// POSIX_SPAWN_CLOEXEC_DEFAULT keeps. A chdir action names no descriptor for inheritance
// (XNU marks only what an action creates or hands on), so a descriptor left in its union
// by the caller must not survive.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/fileport.h"
#include "../../kernel/kevent.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/spawn_file_actions.h"
#include "../../kernel/trap.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}
namespace trap {
void net_fd_closed(int) {}
void necp_duplicated(int, int, bool, bool) {}
}  // namespace trap
namespace fileport {
bool is_endpoint(int) { return false; }
}  // namespace fileport
namespace kevent {
void socket_gone(int) {}
void socket_duplicated(int, int) {}
}  // namespace kevent
namespace proc {
bool is_image_fd(int) { return false; }
}  // namespace proc
}  // namespace idroid

namespace {

int g_failures = 0;
char g_root[4000];
char g_file[4096];

// XNU's _psfa_action_t and the _posix_spawn_file_actions around it, as the guest passes
// them: the allocation and action counts, then per action its type, descriptor and
// arguments (a path is PATH_MAX bytes).
constexpr int kActionSize = 1040;
struct Action {
  uint8_t bytes[kActionSize];
};
struct FileActions {
  int32_t alloc = 8;
  int32_t count = 0;
  Action act[8];

  Action& add(int type, int fd) {
    Action& a = act[count++];
    memset(&a, 0, sizeof a);
    memcpy(a.bytes, &type, 4);
    memcpy(a.bytes + 4, &fd, 4);
    return a;
  }
  void open(int fd, int oflag, const char* path) {
    Action& a = add(0, fd);
    memcpy(a.bytes + 8, &oflag, 4);
    uint16_t mode = 0644;
    memcpy(a.bytes + 12, &mode, 2);
    strcpy(reinterpret_cast<char*>(a.bytes + 14), path);
  }
  void close(int fd) { add(1, fd); }
  void dup2(int fd, int nfd) {
    Action& a = add(2, fd);
    memcpy(a.bytes + 8, &nfd, 4);
  }
  void inherit(int fd) { add(3, fd); }
  void chdir(const char* path, int filedes) {
    Action& a = add(5, filedes);
    strcpy(reinterpret_cast<char*>(a.bytes + 8), path);
  }
};

// A fresh descriptor at a number the actions name, from a host path.
int open_at(const char* host, int want, int flags = O_RDONLY) {
  int fd = open(host, flags);
  if (fd < 0) return -1;
  if (fd == want) return fd;
  close(want);  // the test's own numbers are free; be sure
  if (dup2(fd, want) < 0) return -1;
  close(fd);
  return want;
}

bool open_flag(int fd) { return fcntl(fd, F_GETFD) >= 0; }

// With CLOEXEC_DEFAULT the close takes every descriptor with it, the test's own
// included, so each case runs in a child and answers by its exit status.
void run(const char* name, bool (*body)()) {
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) _exit(body() ? 0 : 1);
  int st = 0;
  waitpid(pid, &st, 0);
  bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
  printf("%s: %s\n", ok ? "ok" : "FAIL", name);
  if (!ok) ++g_failures;
}

bool open_action() {
  FileActions fa;
  fa.open(60, O_RDONLY, "/f");
  idroid::spawn::apply_file_actions(&fa, false, -1);
  char c = 0;
  return open_flag(60) && read(60, &c, 1) == 1 && c == 'x';
}

bool close_action() {
  if (open_at(g_file, 61) < 0) return false;
  FileActions fa;
  fa.close(61);
  idroid::spawn::apply_file_actions(&fa, false, -1);
  return !open_flag(61);
}

bool dup2_clears_cloexec() {
  if (open_at(g_file, 60) < 0 || open_at(g_file, 61) < 0) return false;
  if (fcntl(61, F_SETFD, FD_CLOEXEC) < 0) return false;
  FileActions fa;
  fa.dup2(60, 61);
  idroid::spawn::apply_file_actions(&fa, false, -1);
  return (fcntl(61, F_GETFD) & FD_CLOEXEC) == 0;
}

bool dup2_keeps_only_its_target() {
  if (open_at(g_file, 60) < 0 || open_at(g_file, 61) < 0) return false;
  FileActions fa;
  fa.dup2(60, 61);
  idroid::spawn::apply_file_actions(&fa, true, -1);
  return open_flag(61) && !open_flag(60);
}

bool inherit_clears_cloexec() {
  if (open_at(g_file, 62) < 0) return false;
  if (fcntl(62, F_SETFD, FD_CLOEXEC) < 0) return false;
  FileActions fa;
  fa.inherit(62);
  idroid::spawn::apply_file_actions(&fa, false, -1);
  return (fcntl(62, F_GETFD) & FD_CLOEXEC) == 0;
}

// The defect: a chdir action has no descriptor of its own - its path is the union's
// other member - but the field beside it must not count as one named for inheritance.
bool chdir_keeps_no_descriptor() {
  if (open_at(g_file, 64) < 0) return false;
  FileActions fa;
  fa.chdir("/d", 64);
  idroid::spawn::apply_file_actions(&fa, true, -1);
  return !open_flag(64) && strcmp(idroid::path::cwd(), "/d") == 0;
}

bool cloexec_default_closes_the_unnamed() {
  if (open_at(g_file, 65) < 0) return false;
  idroid::spawn::apply_file_actions(nullptr, true, -1);
  return !open_flag(65) && !open_flag(0) && !open_flag(1) && !open_flag(2);
}

bool cloexec_default_keeps_the_log() {
  if (open_at(g_file, 66) < 0) return false;
  idroid::spawn::apply_file_actions(nullptr, true, 66);
  return open_flag(66);
}

bool without_the_flag_nothing_closes() {
  if (open_at(g_file, 67) < 0) return false;
  idroid::spawn::apply_file_actions(nullptr, false, -1);
  return open_flag(67);
}

}  // namespace

int main() {
  // A scratch tree beside this program (writable where the test runs: a device's
  // /data/local/tmp/idroid, or the checkout on a local target).
  ssize_t n = readlink("/proc/self/exe", g_root, sizeof g_root - 1);
  if (n <= 0) {
    printf("FAIL: /proc/self/exe\n");
    return 1;
  }
  g_root[n] = 0;
  char* slash = strrchr(g_root, '/');
  if (!slash) {
    printf("FAIL: /proc/self/exe\n");
    return 1;
  }
  strcpy(slash + 1, "spawnactionstest.XXXXXX");
  if (!mkdtemp(g_root)) {
    printf("FAIL: mkdtemp\n");
    return 1;
  }
  snprintf(g_file, sizeof g_file, "%s/f", g_root);
  int f = open(g_file, O_CREAT | O_WRONLY, 0644);
  if (f < 0 || write(f, "x", 1) != 1) {
    printf("FAIL: %s\n", g_file);
    return 1;
  }
  close(f);
  char dir[4096];
  snprintf(dir, sizeof dir, "%s/d", g_root);
  if (mkdir(dir, 0755) != 0) {
    printf("FAIL: %s\n", dir);
    return 1;
  }
  idroid::path::set_root(g_root);

  run("open action opens its descriptor", open_action);
  run("close action closes", close_action);
  run("dup2 clears close-on-exec on its target", dup2_clears_cloexec);
  run("dup2 keeps only its target under CLOEXEC_DEFAULT", dup2_keeps_only_its_target);
  run("inherit clears close-on-exec", inherit_clears_cloexec);
  run("chdir action keeps no descriptor", chdir_keeps_no_descriptor);
  run("CLOEXEC_DEFAULT closes the unnamed", cloexec_default_closes_the_unnamed);
  run("CLOEXEC_DEFAULT keeps the log descriptor", cloexec_default_keeps_the_log);
  run("without the flag nothing closes", without_the_flag_nothing_closes);

  unlink(g_file);
  char sub[4096];
  snprintf(sub, sizeof sub, "%s/d", g_root);
  rmdir(sub);
  rmdir(g_root);

  if (g_failures) {
    printf("%d host test(s) failed\n", g_failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
