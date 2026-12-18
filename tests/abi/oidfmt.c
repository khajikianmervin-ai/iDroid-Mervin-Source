// SPDX-License-Identifier: GPL-3.0-or-later

// sysctl.oidfmt ({0, 4, oid...}): a variable's type and format, which sysctl(8) reads before
// its value ("sysctl hw.ncpu": "couldn't find format of oid" without it), and sysctl.name
// ({0, 1, oid...}), the name it prints.
#include "abi.h"
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>

static void fmt(const char* name) {
  int mib[CTL_MAXNAME + 2] = {0, 4};
  size_t n = CTL_MAXNAME;
  char key[64];
  snprintf(key, sizeof key, "%s", name);
  if (sysctlnametomib(name, mib + 2, &n) != 0) {
    REC(key, "no oid, errno %d", errno);
    return;
  }
  char buf[256] = {0};
  size_t len = sizeof buf;
  if (sysctl(mib, (u_int)(n + 2), buf, &len, 0, 0) != 0) {
    REC(key, "errno %d", errno);
    return;
  }
  unsigned kind;
  memcpy(&kind, buf, 4);
  int namemib[CTL_MAXNAME + 2] = {0, 1};
  memcpy(namemib + 2, mib + 2, n * sizeof(int));
  char back[128] = {0};
  size_t blen = sizeof back;
  int nr = sysctl(namemib, (u_int)(n + 2), back, &blen, 0, 0);
  REC(key, "type %u readable %d format %s, name %s", kind & CTLTYPE, !!(kind & CTLFLAG_RD), buf + 4,
      nr ? "error" : !strcmp(back, name) && blen == strlen(name) + 1 ? "the same" : back);
}

int main(void) {
  fmt("hw.ncpu");
  fmt("hw.memsize");
  fmt("hw.pagesize");
  fmt("kern.ostype");
  fmt("kern.osrelease");
  fmt("kern.boottime");
  ABI_END();
  return 0;
}
