// SPDX-License-Identifier: GPL-3.0-or-later

// What Finder's copy asks of the kernel (DesktopServicesHelper, copyfile): mkdir_extended
// (mkdirx_np) makes each folder of the copy; accessx_np's read rights (_RATTR_OK, _REXT_OK,
// _RPERM_OK) are read rights, granted on a folder its owner cannot write; and a symbolic
// link opened with O_SYMLINK is on the same device lstat names, which copyfile checks before
// it copies the link.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "abi.h"

static void rec_access(const char* key, const char* path, int flags) {
  char buf[PATH_MAX + 64];
  memset(buf, 0, sizeof buf);
  struct accessx_descriptor* d = (struct accessx_descriptor*)buf;
  size_t n = strlen(path) + 1;
  d->ad_name_offset = sizeof *d;
  d->ad_flags = flags;
  memcpy(buf + sizeof *d, path, n);
  int result = -1;
  int r = accessx_np(d, sizeof *d + n, &result, geteuid());
  REC(key, "r=%d result=%d", r, r ? -1 : result);
}

int main(void) {
  if (geteuid() == 0 && (setgid(501) != 0 || setuid(501) != 0)) return 1;
  umask(022);

  char raw_dir[] = "/tmp/abi-finder-copy-XXXXXX";
  if (!mkdtemp(raw_dir)) return 1;
  char dir[PATH_MAX];
  if (!realpath(raw_dir, dir)) return 1;

  // mkdir_extended with a mode and no owner or ACL: what mkdirx_np sends.
  char made[PATH_MAX];
  snprintf(made, sizeof made, "%s/made", dir);
  filesec_t fsec = filesec_init();
  mode_t mode = 0755;
  if (!fsec || filesec_set_property(fsec, FILESEC_MODE, &mode) != 0) return 1;
  errno = 0;
  int r = mkdirx_np(made, fsec);
  REC("mkdirx_np", "r=%d errno=%d", r, r ? errno : 0);
  struct stat st;
  r = stat(made, &st);
  REC("mkdirx_np made", "r=%d dir=%d mode=%o mine=%d", r, r == 0 && S_ISDIR(st.st_mode),
      r == 0 ? (unsigned)(st.st_mode & 07777) : 0u, r == 0 && st.st_uid == geteuid());
  errno = 0;
  r = mkdirx_np(made, fsec);
  REC("mkdirx_np again", "r=%d errno=%d", r, r ? errno : 0);
  filesec_free(fsec);

  // A folder its owner may read and search but not write.
  char ro[PATH_MAX];
  snprintf(ro, sizeof ro, "%s/ro", dir);
  if (mkdir(ro, 0755) != 0 || chmod(ro, 0555) != 0) return 1;
  rec_access("access read", ro, _READ_OK);
  rec_access("access rattr", ro, _RATTR_OK);
  rec_access("access rext", ro, _REXT_OK);
  rec_access("access rperm", ro, _RPERM_OK);
  rec_access("access read rattr rext rperm", ro, _READ_OK | _RATTR_OK | _REXT_OK | _RPERM_OK);
  rec_access("access write", ro, _WRITE_OK);

  // A symbolic link: fstat of its O_SYMLINK descriptor and lstat of its name agree.
  char lnk[PATH_MAX];
  snprintf(lnk, sizeof lnk, "%s/lnk", dir);
  if (symlink("made", lnk) != 0) return 1;
  struct stat by_name, by_fd;
  int lr = lstat(lnk, &by_name);
  int fd = open(lnk, O_RDONLY | O_SYMLINK);
  int fr = fd >= 0 ? fstat(fd, &by_fd) : -1;
  REC("symlink fstat", "lstat=%d open=%d fstat=%d link=%d same_dev=%d same_ino=%d", lr, fd >= 0, fr,
      fr == 0 && S_ISLNK(by_fd.st_mode), lr == 0 && fr == 0 && by_name.st_dev == by_fd.st_dev,
      lr == 0 && fr == 0 && by_name.st_ino == by_fd.st_ino);
  if (fd >= 0) close(fd);

  unlink(lnk);
  chmod(ro, 0755);
  rmdir(ro);
  rmdir(made);
  rmdir(dir);
  ABI_END();
  return 0;
}
