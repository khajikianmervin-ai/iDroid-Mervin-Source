// SPDX-License-Identifier: GPL-3.0-or-later

// kernel/netfs.cpp for the host tests that link the calls on files without it: a guest that has
// no network volumes.
#include "../../kernel/netfs.h"

namespace idroid::netfs {
bool enabled() { return false; }
bool any() { return false; }
uint32_t generation() { return 0; }
const Volume* volume(int) { return nullptr; }
const Volume* of_guest(const char*) { return nullptr; }
const Volume* of_host(const char*) { return nullptr; }
int mount(const NetfsMountArgs&, const char*, uint32_t, uint32_t, uint32_t) { return 45; }  // ENOTSUP
int unmount(const char*, bool) { return 45; }
int ask(const void*, char*, size_t*) { return 45; }
void look(const char*) {}
void look_into(const char*) {}
int opening(const char*, int*) { return 0; }
int reading(int, int64_t, uint64_t) { return 0; }
int changing(int, bool, bool) { return 0; }
void closing(int) {}
int flush(int) { return 0; }
int whole(const char*) { return 0; }
void dated(const char*) {}
void dated(int) {}
int call(uint32_t, const char*, const char*, uint32_t) { return 45; }
void space(const Volume&, uint64_t*, uint64_t*) {}
}  // namespace idroid::netfs
