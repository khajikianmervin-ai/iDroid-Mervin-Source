// SPDX-License-Identifier: GPL-3.0-or-later

// chroot(2): from then on no path of the process leads out of the directory, not "..", nor a link
// to an absolute path, and its children have it too. Only the superuser may call it.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++failures;
}
static int there(const char* p) { struct stat st; return stat(p, &st) == 0; }
static void touch(const char* p) { close(open(p, O_CREAT | O_WRONLY, 0644)); }

int main(void) {
  char dir[] = "/private/var/tmp/chroot.XXXXXX", in[128], out[128];
  if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
  snprintf(in, sizeof in, "%s/in", dir); mkdir(in, 0755);
  snprintf(out, sizeof out, "%s/outside", dir); touch(out);
  char p[160];
  snprintf(p, sizeof p, "%s/file", in); touch(p);
  snprintf(p, sizeof p, "%s/link", in); symlink("/file", p);
  snprintf(p, sizeof p, "%s/escape", in); symlink(out, p);
  fflush(stdout);
  pid_t pid = fork();
  if (!pid) {
    check(chroot("/private/var/tmp/not-there") == -1 && errno == ENOENT, "a directory that is not there: ENOENT");
    check(chroot(out) == -1 && errno == ENOTDIR, "a file: ENOTDIR");
    check(chroot(in) == 0 && chdir("/") == 0, "a directory");
    check(there("/file") && there("file"), "its file is at the root");
    check(there("/link"), "a link to an absolute path starts at the new root");
    check(!there("/escape") && !there(out), "what is outside is not found by its path or a link");
    check(!there("/../outside") && !there("../../outside") && there("/../file"), "\"..\" of the root is the root");
    fflush(stdout);
    pid_t kid = fork();
    if (!kid) _exit(there("/file") && !there(out) ? 0 : 1);
    int st = 1;
    waitpid(kid, &st, 0);
    check(st == 0, "a child has it too");
    seteuid(501);
    check(chroot("/") == -1 && errno == EPERM, "not for anyone but the superuser");
    fflush(stdout);
    _exit(failures);
  }
  int st = 1;
  waitpid(pid, &st, 0);
  check(there(out), "the parent is not changed");
  unlink(p);
  snprintf(p, sizeof p, "%s/link", in); unlink(p);
  snprintf(p, sizeof p, "%s/file", in); unlink(p);
  unlink(out); rmdir(in); rmdir(dir);
  if (st) ++failures;
  printf(failures ? "chroot: FAILED\n" : "chroot: all ok\n");
  return failures != 0;
}
