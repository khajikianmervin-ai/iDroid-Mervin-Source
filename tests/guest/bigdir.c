// SPDX-License-Identifier: GPL-3.0-or-later

// A directory with more entries than one getattrlistbulk buffer holds: every record must
// lie inside the buffer, every name must come back once, and fts (removefile) must be
// able to walk and delete it.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <removefile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/fsgetpath.h>
#include <sys/stat.h>
#include <unistd.h>

// Resolving one missing bookmark component must not forget the others.
// Put the target beyond the fallback walk's depth, so only the path learned
// from getattrlist can answer. The wide directory exercises cache pressure.
static int bookmark(const char* dir) {
  char path[256], out[1024];
  snprintf(path, sizeof path, "%s/deep", dir);
  for (int i = 0; i < 10; ++i) {
    if (i) strcat(path, "/d");
    if (mkdir(path, 0700)) return 0;
  }
  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FSID | ATTR_CMN_FILEID};
  struct __attribute__((packed)) { uint32_t len; fsid_t fsid; uint64_t ino; } r;
  if (getattrlist(path, &al, &r, sizeof r, 0)) return 0;
  fsid_t fs = r.fsid;
  if (fsgetpath(out, sizeof out, &fs, r.ino) < 0) return 0;
  if (fsgetpath(out, sizeof out, &fs, UINT64_MAX) >= 0 || errno != ENOENT) return 0;
  if (fsgetpath(out, sizeof out, &fs, r.ino) < 0) return 0;
  // The download service also enumerates unrelated directories between
  // resolving the temporary file and moving it to the destination.
  for (int i = 0; i < 8; ++i) {
    strcat(path, "/d");
    if (mkdir(path, 0700) || getattrlist(path, &al, &r, sizeof r, 0)) return 0;
    DIR* d = opendir(dir);
    if (!d) return 0;
    while (readdir(d)) {}
    closedir(d);
    struct stat st;
    if (fsgetpath(out, sizeof out, &fs, r.ino) < 0 || stat(out, &st) || st.st_ino != r.ino) return 0;
  }
  return 1;
}

int main(void) {
  const char* dir = "/tmp/bigdir";
  enum { kFiles = 700 };
  removefile(dir, NULL, REMOVEFILE_RECURSIVE);
  mkdir(dir, 0755);
  char p[512];
  for (int i = 0; i < kFiles; ++i) {
    snprintf(p, sizeof p, "%s/entry-with-a-rather-long-name-%04d.lproj", dir, i);
    if (i % 3 == 0) mkdir(p, 0755); else close(open(p, O_CREAT | O_WRONLY, 0644));
  }
  struct attrlist al = {0};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | ATTR_CMN_FILEID;
  int d = open(dir, O_RDONLY | O_DIRECTORY);
  static unsigned char buf[8192];
  static char seen[kFiles];
  int total = 0, calls = 0, bad = 0, n;
  while ((n = getattrlistbulk(d, &al, buf, sizeof buf, 0)) > 0) {
    ++calls;
    unsigned char* r = buf;
    for (int i = 0; i < n; ++i) {
      unsigned len;
      memcpy(&len, r, 4);
      attrreference_t name;
      memcpy(&name, r + 4 + sizeof(attribute_set_t), sizeof name);
      const char* nm = (const char*)r + 4 + sizeof(attribute_set_t) + name.attr_dataoffset;
      if (r + len > buf + sizeof buf || (const unsigned char*)nm + name.attr_length > buf + sizeof buf) { ++bad; break; }
      int idx = atoi(nm + strlen("entry-with-a-rather-long-name-"));
      if (idx >= 0 && idx < kFiles) seen[idx]++;
      r += len;
      ++total;
    }
  }
  close(d);
  int once = 0;
  for (int i = 0; i < kFiles; ++i) once += seen[i] == 1;
  printf("bulk: %d entries in %d calls, %d seen exactly once, %d records outside the buffer\n", total, calls, once, bad);

  char* paths[] = {(char*)dir, NULL};
  FTS* f = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
  int walked = 0;
  for (FTSENT* e; (e = fts_read(f));)
    if (e->fts_info == FTS_F || e->fts_info == FTS_D) ++walked;
  fts_close(f);
  printf("fts: %d of %d\n", walked, kFiles + 1);
  int kept = bookmark(dir);
  printf("bookmark after miss: %s\n", kept ? "found" : "lost");
  int rr = removefile(dir, NULL, REMOVEFILE_RECURSIVE);
  printf("removefile: %d, directory %s\n", rr, access(dir, F_OK) == 0 ? "still there" : "gone");
  printf(total == kFiles && once == kFiles && !bad && walked == kFiles + 1 && kept && rr == 0 ? "done\n" : "FAILED\n");
  return 0;
}
