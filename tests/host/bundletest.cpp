// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of darwin::app_bundle_denies (kernel/darwin.cpp): mobile may not remove what is in
// an installed app's directory that is not its own (#1978).
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "../../kernel/darwin.h"

namespace d = idroid::darwin;

static int failures;

static void expect(const char* what, int got, int want) {
  if (got == want) {
    printf("ok   %s\n", what);
    return;
  }
  printf("FAIL %s: %d, want %d\n", what, got, want);
  ++failures;
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  std::string root = std::string(tmp) + "/bundletest.XXXXXX";
  if (!mkdtemp(root.data())) {
    perror("mkdtemp");
    return 2;
  }
  const std::string app = root + "/private/var/containers/Bundle/Application/ID/A.app";
  const std::string data = root + "/private/var/mobile/Documents";
  if (system(("mkdir -p " + app + "/dir " + data).c_str()) != 0) return 2;
  const std::string file = app + "/resource", missing = app + "/none";
  close(open(file.c_str(), O_CREAT | O_WRONLY, 0644));
  chmod(app.c_str(), 0755);

  expect("mobile removes from a root-owned bundle", d::app_bundle_denies(file.c_str(), 501, 501, true), d::EACCES_);
  expect("or a directory in it", d::app_bundle_denies((app + "/dir").c_str(), 501, 501, true), d::EACCES_);
  expect("or renames onto a new name in it", d::app_bundle_denies(missing.c_str(), 501, 501, false), d::EACCES_);
  expect("a missing entry is left to the call", d::app_bundle_denies(missing.c_str(), 501, 501, true), 0);
  expect("root may", d::app_bundle_denies(file.c_str(), 0, 0, true), 0);
  expect("installd may", d::app_bundle_denies(file.c_str(), 33, 33, true), 0);
  expect("mobile's own data is not asked", d::app_bundle_denies((data + "/x").c_str(), 501, 501, false), 0);

  // A directory recorded as mobile's is mobile's to change. A file system without extended
  // attributes records no owner.
  d::set_owner(app.c_str(), -1, 501, 501);
  struct stat st;
  stat(app.c_str(), &st);
  d::apply_guest_mode(st, app.c_str(), -1);
  if (st.st_uid == 501) expect("mobile's own directory", d::app_bundle_denies(file.c_str(), 501, 501, true), 0);

  if (system(("rm -rf " + root).c_str()) != 0) return 2;
  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
