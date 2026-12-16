// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the disk images' volumes (kernel/diskimage.cpp):
// - the f_mntfromname a volume gets (mount_source) is cut to the mount table's room at a whole
//   character, never inside a UTF-8 sequence or a %-escape, so statfs and
//   ATTR_VOL_MOUNTEDDEVICE give no malformed UTF-8 for a long non-ASCII name;
// - an eject moves the volume's files into a hidden folder of /Volumes before deleting them,
//   and a boot removes such a folder that an eject cut short (the guest powered off during
//   the deletion), as it does an attach's staging folder and the volumes still attached;
// - an eject leaves the mount table, moves the files and takes its volume out of the list of
//   attached volumes under the list's lock, before deleting them: an attach that reuses the
//   mount point meanwhile stays listed and is never moved away;
// - a list that cannot be written is left whole.
//   scripts/test-host.sh
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <ctime>
#include <string>
#include <thread>

#include "../../kernel/diskimage.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"

namespace idroid {
uint32_t g_log_mask = 0;
char g_exe_path[1024];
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
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

// Whether s is well-formed UTF-8 (no cut sequence at its end).
static bool valid_utf8(const char* s) {
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p;) {
    size_t len = *p < 0x80 ? 1 : (*p & 0xe0) == 0xc0 ? 2 : (*p & 0xf0) == 0xe0 ? 3 : (*p & 0xf8) == 0xf0 ? 4 : 0;
    if (!len) return false;
    for (size_t i = 1; i < len; ++i)
      if ((p[i] & 0xc0) != 0x80) return false;
    p += len;
  }
  return true;
}

// Whether every '%' of s starts a whole escape.
static bool whole_escapes(const char* s) {
  for (const char* p = strchr(s, '%'); p; p = strchr(p + 1, '%'))
    if (!p[1] || !p[2]) return false;
  return true;
}

static std::string source(const std::string& name) {
  char out[diskimage::kSourceMax];
  diskimage::mount_source(name.c_str(), out, sizeof out);
  return out;
}

static void test_mount_source() {
  check(source("Firefox") == "idroid-dmg:Firefox", "an ASCII name is kept");
  check(source("My Disk/1") == "idroid-dmg:My%20Disk%2F1", "spaces and slashes are escaped");
  check(source("Caf\xc3\xa9") == "idroid-dmg:Caf\xc3\xa9", "a whole UTF-8 character is kept");
  check(source("a\xff" "b") == "idroid-dmg:a%FFb", "a byte of no character is escaped");
  check(source("a\xe4\xb8") == "idroid-dmg:a%E4%B8", "a cut character in the name is escaped");

  // 39 three-byte characters: 11 + 117 bytes, one more than the room. The last one goes whole.
  std::string han;
  for (int i = 0; i < 39; ++i) han += "\xe4\xb8\xad";  // U+4E2D
  std::string s = source(han);
  check(s.size() == 11 + 38 * 3, "39 CJK characters: 38 fit");
  check(valid_utf8(s.c_str()), "39 CJK characters: valid UTF-8");

  // Four-byte characters at each offset from the end of the room.
  for (int pad = 0; pad < 4; ++pad) {
    std::string name(static_cast<size_t>(pad), 'x');
    for (int i = 0; i < 40; ++i) name += "\xf0\x9f\x98\x80";  // U+1F600
    s = source(name);
    char what[64];
    snprintf(what, sizeof what, "four-byte characters after %d bytes: valid UTF-8, fits", pad);
    check(valid_utf8(s.c_str()) && s.size() < diskimage::kSourceMax && s.size() + 4 >= diskimage::kSourceMax - 1,
          what);
  }

  // Escapes at each offset from the end of the room.
  for (int pad = 0; pad < 3; ++pad) {
    std::string name(static_cast<size_t>(pad), 'x');
    name += std::string(60, ' ');
    s = source(name);
    char what[64];
    snprintf(what, sizeof what, "escapes after %d bytes: whole, fits", pad);
    check(whole_escapes(s.c_str()) && s.size() < diskimage::kSourceMax && s.size() + 3 >= diskimage::kSourceMax - 1,
          what);
  }

  // A name that fills the room exactly is not cut.
  std::string exact(diskimage::kSourceMax - 1 - 11, 'a');
  check(source(exact) == "idroid-dmg:" + exact, "a name that fits exactly is whole");
}

static void put_file(const std::string& p, size_t size) {
  int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) fatal("open %s: %s", p.c_str(), strerror(errno));
  std::string data(size, 'd');
  if (write(fd, data.data(), data.size()) != static_cast<ssize_t>(data.size())) fatal("write %s", p.c_str());
  close(fd);
}

static void make_tree(const std::string& dir) {
  mkdir(dir.c_str(), 0755);
  mkdir((dir + "/App.app").c_str(), 0755);
  put_file(dir + "/App.app/binary", 1 << 16);
  put_file(dir + "/readme", 100);
}

static bool exists(const std::string& p) {
  struct stat st;
  return lstat(p.c_str(), &st) == 0;
}

// The names in dir that start with prefix.
static int count_prefixed(const std::string& dir, const char* prefix) {
  int n = 0;
  if (DIR* d = opendir(dir.c_str())) {
    while (dirent* e = readdir(d))
      if (strncmp(e->d_name, prefix, strlen(prefix)) == 0) ++n;
    closedir(d);
  }
  return n;
}

static std::string read_file(const std::string& p) {
  std::string all;
  if (FILE* f = fopen(p.c_str(), "r")) {
    char buf[512];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) all.append(buf, n);
    fclose(f);
  }
  return all;
}

// The lock attaches and ejects hold (diskimage.cpp: lock_list), as another process holds it.
static int hold_list_lock(const std::string& top) {
  int fd = open((top + "/attached-volumes.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0 || flock(fd, LOCK_EX) != 0) fatal("attached-volumes.lock: %s", strerror(errno));
  return fd;
}

static void write_list(const std::string& top, const std::string& content) {
  FILE* l = fopen((top + "/attached-volumes").c_str(), "w");
  if (!l) fatal("attached-volumes: %s", strerror(errno));
  fputs(content.c_str(), l);
  fclose(l);
}

// While an eject deletes a large volume, another attach takes its mount point and lists it
// (as attach does: under the list's lock). The eject must not take that record out.
static void test_reuse_during_eject(const std::string& top) {
  std::string root = top + "/root", volumes = root + "/Volumes", vol = volumes + "/Big";
  std::string list = top + "/attached-volumes";
  for (int attempt = 0; attempt < 5; ++attempt) {
    mkdir(vol.c_str(), 0755);
    int files = 4000 << attempt;
    for (int d = 0; d < files / 200; ++d) {
      std::string sub = vol + "/d" + std::to_string(d);
      mkdir(sub.c_str(), 0755);
      for (int f = 0; f < 200; ++f) put_file(sub + "/f" + std::to_string(f), 0);
    }
    if (trap::add_volume("/Volumes/Big", "idroid-dmg:Big", "Big", 0x1, "/Users/u/Big.dmg", 1, 3, 1 << 20, 0) < 0)
      fatal("add_volume Big");
    write_list(top, vol + "\n");

    std::atomic<int> detached{-1};
    std::atomic<bool> ended{false};
    std::thread eject([&] {
      detached = diskimage::detach("/Volumes/Big", true);
      ended = true;
    });
    // The mount point free while the eject's folder is still being deleted: the window. Not
    // waited for past the eject's end, or a bound (a broken eject that never moves it).
    bool in_window = false;
    for (time_t deadline = time(nullptr) + 30; !ended && time(nullptr) < deadline;) {
      if ((in_window = !exists(vol) && count_prefixed(volumes, ".idroid-detach-") > 0)) break;
    }
    if (in_window) {
      // The replacement attach: its folder at the mount point, listed under the lock.
      int fd = hold_list_lock(top);
      mkdir(vol.c_str(), 0755);
      int lf = open(list.c_str(), O_WRONLY | O_APPEND);
      std::string line = vol + "\n";
      if (lf < 0 || write(lf, line.data(), line.size()) < 0) fatal("append to the list");
      close(lf);
      close(fd);
    }
    eject.join();
    check(detached == 0, "the large volume is ejected");
    if (detached != 0) return;
    if (!in_window) {
      printf("the eject was too quick to see (%d files): again with more\n", files);
      continue;
    }
    check(read_file(list).find(vol + "\n") != std::string::npos,
          "an attach at the mount point during an eject's deletion stays listed");
    check(exists(vol), "the replacement's folder is kept");
    check(count_prefixed(volumes, ".idroid-detach-") == 0, "the eject's folder is gone");
    rmdir(vol.c_str());
    return;
  }
  check(false, "an eject's deletion was seen in progress");
}

// An eject leaves the mount table only once it holds the list's lock: while an attach holds it
// (here, about to take an empty mount point), the volume is still there, so the attach sees it
// attached and goes elsewhere, and the eject never moves the attach's volume away.
static void test_eject_waits_for_lock(const std::string& top) {
  std::string volumes = top + "/root/Volumes", vol = volumes + "/Empty";
  mkdir(vol.c_str(), 0755);  // an empty volume: an attach could rmdir it
  if (trap::add_volume("/Volumes/Empty", "idroid-dmg:Empty", "Empty", 0x1, "/Users/u/Empty.dmg", 1, 4, 1 << 20, 0) < 0)
    fatal("add_volume Empty");
  write_list(top, vol + "\n");
  int fd = hold_list_lock(top);
  std::atomic<int> detached{-1};
  std::thread eject([&] { detached = diskimage::detach("/Volumes/Empty", true); });
  usleep(300 * 1000);
  check(trap::is_volume("/Volumes/Empty") && exists(vol) && detached == -1,
        "an eject waits for the list's lock before it leaves the mount table");
  close(fd);
  eject.join();
  check(detached == 0 && !trap::is_volume("/Volumes/Empty") && !exists(vol), "then it ejects");
  check(read_file(top + "/attached-volumes").empty(), "and its record is gone");
}

// A list that cannot be written is left as it was (never half written), and an eject still
// ejects: the record left only names a folder for the next boot to remove.
static void test_list_write_fails(const std::string& top) {
  std::string volumes = top + "/root/Volumes", vol = volumes + "/Vol2", other = volumes + "/Other";
  make_tree(vol);
  if (trap::add_volume("/Volumes/Vol2", "idroid-dmg:Vol2", "Vol2", 0x1, "/Users/u/Vol2.dmg", 1, 5, 1 << 20, 0) < 0)
    fatal("add_volume Vol2");
  std::string before = other + "\n" + vol + "\n";
  write_list(top, before);
  // The new list's place taken by a folder: it cannot be written.
  std::string blocker = top + "/attached-volumes.new";
  mkdir(blocker.c_str(), 0755);
  put_file(blocker + "/x", 1);
  check(diskimage::detach("/Volumes/Vol2", true) == 0 && !exists(vol), "an eject with an unwritable list ejects");
  check(read_file(top + "/attached-volumes") == before, "the list that could not be written is whole");
  unlink((blocker + "/x").c_str());
  rmdir(blocker.c_str());
}

static void test_eject_and_boot(const std::string& top) {
  std::string root = top + "/root", volumes = root + "/Volumes";
  mkdir(root.c_str(), 0755);
  mkdir(volumes.c_str(), 0755);
  path::set_root(root.c_str());
  trap::init_ino_cache();

  // An eject: the volume's files go, and nothing of them is left anywhere.
  make_tree(volumes + "/Vol");
  check(trap::add_volume("/Volumes/Vol", "idroid-dmg:Vol", "Vol", 0x1, "/Users/u/Vol.dmg", 1, 2, 1 << 20, 0) >= 0,
        "a volume is attached");
  check(trap::is_volume("/Volumes/Vol"), "the volume is in the mount table");
  check(diskimage::detach("/Volumes/Vol", true) == 0, "the volume is ejected");
  check(!trap::is_volume("/Volumes/Vol"), "the volume is out of the mount table");
  check(!exists(volumes + "/Vol"), "the volume's files are gone");
  check(count_prefixed(volumes, ".idroid-detach-") == 0, "no eject folder is left in /Volumes");
  check(count_prefixed(top, ".detached") == 0, "nothing is left beside the root");

  // What a guest powered off in the middle left: an eject's folder (after its rename, before
  // its deletion ended), an attach's staging folder, and a volume still attached (its list).
  make_tree(volumes + "/.idroid-detach-4242-0");
  make_tree(volumes + "/.idroid-attach-4243");
  make_tree(volumes + "/Old");
  make_tree(volumes + "/Kept");
  FILE* list = fopen((top + "/attached-volumes").c_str(), "w");
  if (!list) fatal("attached-volumes: %s", strerror(errno));
  fprintf(list, "%s/Volumes/Old\n", root.c_str());
  fclose(list);
  diskimage::boot();
  check(!exists(volumes + "/.idroid-detach-4242-0"), "boot removes an eject that was cut short");
  check(!exists(volumes + "/.idroid-attach-4243"), "boot removes an attach that was cut short");
  check(!exists(volumes + "/Old"), "boot removes a volume left attached");
  check(exists(volumes + "/Kept/readme"), "boot leaves other folders of /Volumes alone");

  // An eject cut short with no volume ever listed (the first one): still removed.
  make_tree(volumes + "/.idroid-detach-4244-3");
  diskimage::boot();
  check(!exists(volumes + "/.idroid-detach-4244-3"), "boot removes an eject cut short with no list");
}

int main() {
  shm::init();
  test_mount_source();

  const char* dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char top[512];
  snprintf(top, sizeof top, "%s/diskimagetest-XXXXXX", dir);
  if (!mkdtemp(top)) fatal("mkdtemp %s: %s", top, strerror(errno));
  test_eject_and_boot(top);
  test_reuse_during_eject(top);
  test_eject_waits_for_lock(top);
  test_list_write_fails(top);
  std::string rm = std::string("rm -rf '") + top + "'";
  if (system(rm.c_str()) != 0) {}

  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("diskimagetest: all passed\n");
  return 0;
}
