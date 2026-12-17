// SPDX-License-Identifier: GPL-3.0-or-later

// Finder's Connect to Server, for smb:// addresses: a NetFS plug-in in the place of macOS's
// own, which needs a kernel extension that is not here. It asks and mounts through ikernel,
// whose SMB client runs on the host (kernel/netfs.h). What asks for the password, keeps it in
// the keychain and opens the window stays macOS's.
//
// The interface is NetFS/NetFSPlugin.h of the macOS SDK.
#include <NetFS/NetFS.h>
#include <NetFS/NetFSPlugin.h>
#include <NetFS/NetFSUtil.h>

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/sysctl.h>

#include "netfs_wire.h"

typedef struct {
  pthread_mutex_t lock;
  bool open;
  char server[kNetfsString], user[kNetfsString], password[kNetfsString];
  uint32_t port;
} Session;

static bool text(CFTypeRef s, char* out, size_t cap) {
  out[0] = 0;
  return s && CFGetTypeID(s) == CFStringGetTypeID() && CFStringGetCString(s, out, (CFIndex)cap, kCFStringEncodingUTF8);
}

static bool yes(CFDictionaryRef d, CFStringRef key) {
  CFTypeRef v = d ? CFDictionaryGetValue(d, key) : NULL;
  return v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue(v);
}

static CFStringRef plain(CFStringRef s) {  // without its %XX; released with it
  if (!s) return NULL;
  CFStringRef r = CFURLCreateStringByReplacingPercentEscapes(NULL, s, CFSTR(""));
  CFRelease(s);
  return r;
}

static CFMutableDictionaryRef dictionary(void) {
  return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static void put(CFMutableDictionaryRef d, CFStringRef key, CFTypeRef v) {  // takes v over
  if (!v) return;
  CFDictionarySetValue(d, key, v);
  CFRelease(v);
}

// The server of an address. False: it names none.
static bool server_of(CFURLRef url, char* server, uint32_t* port) {
  CFStringRef host = url ? CFURLCopyHostName(url) : NULL;
  bool ok = text(host, server, kNetfsString) && server[0];
  if (host) CFRelease(host);
  const SInt32 p = url ? CFURLGetPortNumber(url) : -1;
  *port = p > 0 ? (uint32_t)p : 0;
  return ok;
}

// ikernel's answer to one of the two questions before mounting.
static int ask(uint32_t op, const char* server, uint32_t port, const char* user, const char* password, char* out,
               size_t* len) {
  NetfsRequest* q = calloc(1, sizeof *q);
  if (!q) return ENOMEM;
  q->magic = NETFS_MAGIC;
  q->op = op;
  q->port = port;
  strlcpy(q->s[0], server, kNetfsString);
  strlcpy(q->s[2], user, kNetfsString);
  strlcpy(q->s[3], password, kNetfsString);
  size_t none = 0;
  int e = sysctlbyname("net.idroid.smb", out, len ? len : &none, q, sizeof *q) ? errno : 0;
  memset_s(q, sizeof *q, 0, sizeof *q);
  free(q);
  return e == EACCES ? EAUTH : e;
}

static netfsError create_session(void** out) {
  Session* s = calloc(1, sizeof *s);
  if (!s) return ENOMEM;
  pthread_mutex_init(&s->lock, NULL);
  *out = s;
  return 0;
}

static netfsError close_session(void* ref) {
  Session* s = ref;
  if (!s) return EINVAL;
  pthread_mutex_destroy(&s->lock);
  memset_s(s, sizeof *s, 0, sizeof *s);
  free(s);
  return 0;
}

static netfsError cancel(void* ref) { return ref ? 0 : EINVAL; }  // what is asked ends by itself

static netfsError server_info(CFURLRef url, void* ref, CFDictionaryRef options, CFDictionaryRef* out) {
  (void)options;
  if (out) *out = NULL;
  char server[kNetfsString];
  uint32_t port;
  if (!ref || !out || !server_of(url, server, &port)) return EINVAL;
  // A guest's knock tells both whether there is a server and whether it takes guests.
  int e = ask(kNetfsSession, server, port, "", "", NULL, NULL);
  if (e && e != EAUTH) return e;
  CFMutableDictionaryRef d = dictionary();
  put(d, kNetFSServerDisplayNameKey, CFStringCreateWithCString(NULL, server, kCFStringEncodingUTF8));
  CFDictionarySetValue(d, kNetFSSupportsChangePasswordKey, kCFBooleanFalse);
  CFDictionarySetValue(d, kNetFSSupportsKerberosKey, kCFBooleanFalse);
  CFDictionarySetValue(d, kNetFSSupportsGuestKey, e ? kCFBooleanFalse : kCFBooleanTrue);
  CFDictionarySetValue(d, kNetFSGuestOnlyKey, kCFBooleanFalse);
  *out = d;
  return 0;
}

static netfsError parse_url(CFURLRef url, CFDictionaryRef* out) {
  char server[kNetfsString];
  uint32_t port;
  if (out) *out = NULL;
  if (!out || !server_of(url, server, &port)) return EINVAL;
  CFMutableDictionaryRef d = dictionary();
  CFDictionarySetValue(d, kNetFSSchemeKey, CFSTR("smb"));
  put(d, kNetFSHostKey, CFStringCreateWithCString(NULL, server, kCFStringEncodingUTF8));
  if (port) put(d, kNetFSAlternatePortKey, CFStringCreateWithFormat(NULL, NULL, CFSTR("%u"), port));
  put(d, kNetFSUserNameKey, plain(CFURLCopyUserName(url)));
  put(d, kNetFSPasswordKey, plain(CFURLCopyPassword(url)));
  CFStringRef path = CFURLCopyPath(url);
  if (path && CFStringGetLength(path) > 1) {
    CFStringRef rest = CFStringHasPrefix(path, CFSTR("/"))
                           ? CFStringCreateWithSubstring(NULL, path, CFRangeMake(1, CFStringGetLength(path) - 1))
                           : CFRetain(path);
    put(d, kNetFSPathKey, plain(rest));
  }
  if (path) CFRelease(path);
  *out = d;
  return 0;
}

static CFStringRef escaped(CFTypeRef s, CFStringRef also) {
  if (!s || CFGetTypeID(s) != CFStringGetTypeID()) return NULL;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  return CFURLCreateStringByAddingPercentEscapes(NULL, s, NULL, also, kCFStringEncodingUTF8);
#pragma clang diagnostic pop
}

static netfsError create_url(CFDictionaryRef d, CFURLRef* out) {
  if (!out) return EINVAL;
  *out = NULL;
  CFTypeRef host = d ? CFDictionaryGetValue(d, kNetFSHostKey) : NULL;
  if (!host || CFGetTypeID(host) != CFStringGetTypeID()) return EINVAL;
  CFMutableStringRef s = CFStringCreateMutableCopy(NULL, 0, CFSTR("smb://"));
  CFStringRef user = escaped(CFDictionaryGetValue(d, kNetFSUserNameKey), CFSTR("@:;/?"));
  CFStringRef password = escaped(CFDictionaryGetValue(d, kNetFSPasswordKey), CFSTR("@:;/?"));
  CFStringRef path = escaped(CFDictionaryGetValue(d, kNetFSPathKey), CFSTR("?"));
  if (user) {
    CFStringAppend(s, user);
    if (password) CFStringAppendFormat(s, NULL, CFSTR(":%@"), password);
    CFStringAppend(s, CFSTR("@"));
  }
  const bool v6 = CFStringFind(host, CFSTR(":"), 0).location != kCFNotFound && !CFStringHasPrefix(host, CFSTR("["));
  CFStringAppendFormat(s, NULL, v6 ? CFSTR("[%@]") : CFSTR("%@"), host);
  CFTypeRef port = CFDictionaryGetValue(d, kNetFSAlternatePortKey);
  if (port) CFStringAppendFormat(s, NULL, CFSTR(":%@"), port);
  if (path) CFStringAppendFormat(s, NULL, CFStringHasPrefix(path, CFSTR("/")) ? CFSTR("%@") : CFSTR("/%@"), path);
  *out = CFURLCreateWithString(NULL, s, NULL);
  if (user) CFRelease(user);
  if (password) CFRelease(password);
  if (path) CFRelease(path);
  CFRelease(s);
  return *out ? 0 : EINVAL;
}

static void connected_as(CFMutableDictionaryRef d, const char* user) {
  if (user[0]) put(d, kNetFSMountedByUserKey, CFStringCreateWithCString(NULL, user, kCFStringEncodingUTF8));
  else CFDictionarySetValue(d, kNetFSMountedByGuestKey, kCFBooleanTrue);
}

static netfsError open_session(CFURLRef url, void* ref, CFDictionaryRef options, CFDictionaryRef* out) {
  Session* s = ref;
  if (out) *out = NULL;
  if (!s) return EINVAL;
  if (yes(options, kNetFSUseKerberosKey)) return EAUTH;
  pthread_mutex_lock(&s->lock);
  s->open = false;
  int e = server_of(url, s->server, &s->port) ? 0 : EINVAL;
  s->user[0] = s->password[0] = 0;
  if (!e && !yes(options, kNetFSUseGuestKey)) {
    if (!options || !text(CFDictionaryGetValue(options, kNetFSUserNameKey), s->user, sizeof s->user)) {
      CFStringRef u = plain(CFURLCopyUserName(url));
      text(u, s->user, sizeof s->user);
      if (u) CFRelease(u);
    }
    if (!options || !text(CFDictionaryGetValue(options, kNetFSPasswordKey), s->password, sizeof s->password)) {
      CFStringRef p = plain(CFURLCopyPassword(url));
      text(p, s->password, sizeof s->password);
      if (p) CFRelease(p);
    }
    if (!s->user[0]) e = EAUTH;  // nobody named, and not asked for as a guest
  }
  if (!e) e = ask(kNetfsSession, s->server, s->port, s->user, s->password, NULL, NULL);
  s->open = !e;
  if (!e && out) {
    CFMutableDictionaryRef d = dictionary();
    connected_as(d, s->user);
    *out = d;
  }
  pthread_mutex_unlock(&s->lock);
  return e;
}

static netfsError shares(void* ref, CFDictionaryRef options, CFDictionaryRef* out) {
  (void)options;
  Session* s = ref;
  if (out) *out = NULL;
  if (!s || !out) return EINVAL;
  size_t len = 256 << 10;
  char* list = malloc(len + 1);
  if (!list) return ENOMEM;
  pthread_mutex_lock(&s->lock);
  int e = s->open ? ask(kNetfsShares, s->server, s->port, s->user, s->password, list, &len) : ENOTCONN;
  pthread_mutex_unlock(&s->lock);
  if (!e) {
    list[len] = 0;
    CFMutableDictionaryRef all = dictionary();
    char* rest = list;
    for (char* line; (line = strsep(&rest, "\n"));) {
      char* name = strsep(&line, "\t");
      char* type = line ? strsep(&line, "\t") : NULL;
      if (!name || !*name || !type || strcmp(type, "disk")) continue;
      CFMutableDictionaryRef one = dictionary();
      CFDictionarySetValue(one, kNetFSHasPasswordKey, kCFBooleanFalse);
      CFDictionarySetValue(one, kNetFSIsHiddenKey, name[strlen(name) - 1] == '$' ? kCFBooleanTrue : kCFBooleanFalse);
      CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
      if (key) {
        CFDictionarySetValue(all, key, one);
        CFRelease(key);
      }
      CFRelease(one);
    }
    *out = all;
  }
  free(list);
  return e;
}

static CFStringRef url_of_mount(const char* from) {  // "//user@server/share"
  CFStringRef raw = CFStringCreateWithCString(NULL, from, kCFStringEncodingUTF8);
  CFStringRef clean = escaped(raw, NULL);
  CFStringRef url = clean ? CFStringCreateWithFormat(NULL, NULL, CFSTR("smb:%@"), clean) : NULL;
  if (raw) CFRelease(raw);
  if (clean) CFRelease(clean);
  return url;
}

static CFDictionaryRef info_of(const struct statfs* fs, bool already) {
  CFMutableDictionaryRef d = dictionary();
  char user[kNetfsString] = "";
  const char* at = strrchr(fs->f_mntfromname, '@');
  if (at && !strncmp(fs->f_mntfromname, "//", 2))
    snprintf(user, sizeof user, "%.*s", (int)(at - fs->f_mntfromname - 2), fs->f_mntfromname + 2);
  connected_as(d, user);
  put(d, kNetFSMountPathKey, CFStringCreateWithFileSystemRepresentation(NULL, fs->f_mntonname));
  put(d, kNetFSMountedURLKey, url_of_mount(fs->f_mntfromname));
  if (already) CFDictionarySetValue(d, kNetFSAlreadyMountedKey, kCFBooleanTrue);
  return d;
}

static netfsError mount_share(void* ref, CFURLRef url, CFStringRef point, CFDictionaryRef options, CFDictionaryRef* out) {
  Session* s = ref;
  if (out) *out = NULL;
  char on[MAXPATHLEN], share[kNetfsString] = "";
  if (!s || !url || !point || !CFStringGetFileSystemRepresentation(point, on, sizeof on)) return EINVAL;
  CFStringRef path = plain(CFURLCopyPath(url));
  text(path, share, sizeof share);
  if (path) CFRelease(path);
  // The share is the address's first folder; what opens the window goes on from there.
  char* name = share + strspn(share, "/");
  name[strcspn(name, "/")] = 0;
  if (!*name) return ENOENT;
  int flags = 0;
  CFTypeRef f = options ? CFDictionaryGetValue(options, kNetFSMountFlagsKey) : NULL;
  if (f && CFGetTypeID(f) == CFNumberGetTypeID()) CFNumberGetValue(f, kCFNumberIntType, &flags);
  NetfsMountArgs* a = calloc(1, sizeof *a);
  if (!a) return ENOMEM;
  pthread_mutex_lock(&s->lock);
  const bool open = s->open;
  a->magic = NETFS_MAGIC;
  a->port = s->port;
  strlcpy(a->server, s->server, sizeof a->server);
  strlcpy(a->share, name, sizeof a->share);
  strlcpy(a->user, s->user, sizeof a->user);
  strlcpy(a->password, s->password, sizeof a->password);
  pthread_mutex_unlock(&s->lock);
  int e = open ? 0 : ENOTCONN;
  // As ikernel names it (kernel/netfs.cpp).
  char from[MAXPATHLEN];
  snprintf(from, sizeof from, "//%.200s%s%.400s/%.400s", a->user, a->user[0] ? "@" : "", a->server, a->share);
  struct statfs* all;
  const int n = e || yes(options, kNetFSForceNewSessionKey) ? 0 : getmntinfo_r_np(&all, MNT_NOWAIT);
  for (int i = 0; i < n; ++i) {
    if (strcmp(all[i].f_fstypename, "smbfs") || strcasecmp(all[i].f_mntfromname, from)) continue;
    e = EEXIST;
    if (out) *out = info_of(&all[i], true);
    break;
  }
  if (n > 0) free(all);
  if (!e && mount("smbfs", on, flags, a)) e = errno == EACCES ? EAUTH : errno;
  struct statfs fs;
  if (!e && out && !statfs(on, &fs)) *out = info_of(&fs, false);
  memset_s(a, sizeof *a, 0, sizeof *a);
  free(a);
  return e;
}

static netfsError mount_info(CFStringRef point, CFDictionaryRef* out) {
  char on[MAXPATHLEN];
  struct statfs fs;
  if (out) *out = NULL;
  if (!out || !point || !CFStringGetFileSystemRepresentation(point, on, sizeof on)) return EINVAL;
  if (statfs(on, &fs)) return errno;
  if (strcmp(fs.f_fstypename, "smbfs")) return EINVAL;
  *out = info_of(&fs, false);
  return 0;
}

static NetFSMountInterface_V1 table = {
    NULL,          NetFSQueryInterface, NetFSInterface_AddRef, NetFSInterface_Release, create_session,
    server_info,   parse_url,           create_url,            open_session,           shares,
    mount_share,   cancel,              close_session,         mount_info,
};

// Named by the bundle's Info.plist, which is macOS's own.
__attribute__((visibility("default"))) void* CIFSNetFSInterfaceFactory(CFAllocatorRef allocator, CFUUIDRef type) {
  (void)allocator;
  if (!type || !CFEqual(type, kNetFSTypeID)) return NULL;
  return NetFS_CreateInterface(CFUUIDGetConstantUUIDWithBytes(NULL, 0x92, 0xd4, 0xef, 0xef, 0xf5, 0xaa, 0x11, 0xd5, 0xa1,
                                                              0xee, 0x00, 0x30, 0x65, 0xa0, 0xe6, 0xde),
                               &table);
}
