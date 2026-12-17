// SPDX-License-Identifier: GPL-3.0-or-later

// What ikernel (kernel/netfs.cpp), the SMB client beside it (netfs/netfs-host.cpp) and the
// guest's Connect to Server plug-in (guest/netfs/smb.c) say to each other.
//
// A mounted share is a directory of the host's, the shadow, with the server's tree in it:
// directories as they were last listed, and files of the right size and date whose contents
// are fetched as they are read. A file's state is in its extended attribute kStateAttr:
//   kRemote  some of it has not been fetched (its holes)
//   kClean   all there, and as the server has it
//   kDirty   changed here, to be sent
// Plain C, for the plug-in.
#pragma once
#include <stdint.h>

#define NETFS_MAGIC 0x6964736dU /* "idsm" */

enum {
  kNetfsSession = 1,  // s: server, "", user, password. Whether the server takes them
  kNetfsShares,       // the same; the reply's text is "name\ttype\tcomment\n" for each
  kNetfsMount,        // s: server, share, user, password. text: the shadow directory
  kNetfsUnmount,      // s[0]: shadow; flags 1: even if changes cannot be sent
  // The rest name host paths in a shadow.
  kNetfsList,         // s[0]: a directory, brought up to date
  kNetfsFetch,        // s[0]: a file; off, len: the part that will be read
  kNetfsChange,       // s[0]: a file, fetched whole and marked kDirty; flags 1: emptied
                      // instead; flags 2: it is mapped, and changes without more calls
  kNetfsFlush,        // s[0]: a file, sent if it is kDirty
  kNetfsCreate,       // s[0]: a new file; flags 1: it must not exist on the server
  kNetfsMkdir,
  kNetfsUnlink,
  kNetfsRmdir,
  kNetfsRename,       // s[0] -> s[1]; flags 1: s[1] must not exist
  kNetfsSetTime,      // s[0]: its date here is the server's too
  kNetfsSpace,        // s[0]: shadow; v: total, free (bytes)
};

enum { kNetfsString = 1024, kNetfsStrings = 4 };

typedef struct NetfsRequest {
  uint32_t magic, op, flags, port;  // port 0: 445
  uint64_t off, len;
  char s[kNetfsStrings][kNetfsString];
} NetfsRequest;

// `bytes` of text follow. err is a Linux errno (0: done), translated for the plug-in.
typedef struct NetfsReply {
  uint32_t magic;
  int32_t err;
  uint64_t v[2];
  uint32_t bytes, pad;
} NetfsReply;

// mount(2)'s data for the type "smbfs" (the plug-in's; not what mount_smbfs passes).
typedef struct NetfsMountArgs {
  uint32_t magic, port;
  char server[kNetfsString], share[kNetfsString], user[kNetfsString], password[kNetfsString];
} NetfsMountArgs;

#define NETFS_STATE_ATTR "user.idroid.net"
enum { kNetfsRemote = 'R', kNetfsClean = 'C', kNetfsDirty = 'D' };
typedef struct NetfsState {
  uint8_t state, pad[7];
  uint64_t size;   // on the server, when last seen
  int64_t mtime;   // on the server, ns
} NetfsState;
