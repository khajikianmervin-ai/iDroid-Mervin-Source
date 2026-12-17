// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's network volumes. A share of an SMB server is a directory of the host's (the
// shadow, netfs_wire.h) that a client beside the kernel (netfs/netfs-host.cpp) fills: the calls
// here see to it that what a guest looks at is there, and that what it changes is sent.
#pragma once
#include <cstddef>
#include <cstdint>

#include <sys/types.h>

struct NetfsMountArgs;

namespace idroid::netfs {

inline constexpr int kMaxVolumes = 16;

// Clears a password, also where the compiler sees that nothing reads it again.
inline void wipe(void* p, size_t n) {
  for (volatile char* c = static_cast<volatile char*>(p); n; n--) *c++ = 0;
}

struct Volume {
  bool used;
  char on[1024];    // guest path
  char from[1024];  // "//user@server/share"
  char host[1024];  // the shadow
  size_t on_len, host_len;
  uint32_t uid, gid;  // who mounted it: its files are theirs
  uint32_t flags;
  int32_t fsid;
  uint64_t total, avail;
  int64_t space_at;
};

// Before the first fork: starts the client, `program`. Without one nothing can be mounted.
void init(const char* program);
bool enabled();
// Whether there is a volume. Everything below is for then only, and cheap to ask for otherwise.
bool any();
// Changes with every volume that comes or goes.
uint32_t generation();
const Volume* volume(int i);  // nullptr: no volume there
const Volume* of_guest(const char* guest);
const Volume* of_host(const char* host);

// All return 0 or a Darwin errno.
int mount(const NetfsMountArgs& args, const char* on, uint32_t flags, uint32_t uid, uint32_t gid);
int unmount(const char* on, bool force);
// What Connect to Server asks of a server before it mounts (kNetfsSession, kNetfsShares).
// *len: in, the size of text; out, of the answer.
int ask(const void* request, char* text, size_t* len);

// A host path is about to be looked up: its directory is as the server has it, or was.
void look(const char* host);
// The directory is about to be read.
void look_into(const char* host);
// Before open(2), with Linux's flags: a file made is made on the server first.
int opening(const char* host, int* flags);
// Before the descriptor is read (off -1: where it stands), changed, or closed.
int reading(int fd, int64_t off, uint64_t len);
int changing(int fd, bool mapped = false, bool empty = false);
void closing(int fd);
int flush(int fd);
// The whole of a file the kernel itself reads (a program).
int whole(const char* host);
// The date of a file was set.
void dated(const char* host);
void dated(int fd);
// Calls on paths: `op` of netfs_wire.h.
int call(uint32_t op, const char* a, const char* b = nullptr, uint32_t flags = 0);
void space(const Volume& v, uint64_t* total, uint64_t* avail);

}  // namespace idroid::netfs
