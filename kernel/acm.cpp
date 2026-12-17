// SPDX-License-Identifier: GPL-3.0-or-later

// A context is 16 random bytes that a process hands to another to speak of the same
// authentication; credentials are what was shown for it. What is verified here is only
// what a context holds: the store never takes a credential as valid on its own.
//
// The messages were learned by observing macOS 27.3 (26C62) coreauthd's calls: an 8-byte
// header {'DRCS', command, zero, argument, version 2}, then the command's fields,
// little-endian and unaligned.
#include "acm.h"

#include <signal.h>
#include <sys/random.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <mutex>
#include <new>

#include "log.h"
#include "shm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::acm {
namespace {

constexpr char kDaemon[] = "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreauthd";
constexpr int32_t kNotPermitted = static_cast<int32_t>(0xe00002e2);  // kIOReturnNotPermitted
constexpr int32_t kBadParameter = -3, kNoMemory = -4, kNotFound = -7, kUnsupported = -1;
constexpr uint32_t kHeader = 8, kMagic = 0x53435244;
constexpr size_t kContexts = 256, kCredentials = 8, kCredentialMax = 1024, kItems = 8, kItemMax = 512;

constexpr uint32_t kPasscodeValidated = 1;  // a credential, and the requirement of one: the account's password
constexpr uint32_t kPasscodeValidated2 = 10;  // the same credential's later form
constexpr uint32_t kSeed = 13;  // data of every context: what LocalAuthentication scrambles a password with
constexpr uint32_t kPoolVariable = 0x45;  // sizes of the context pools, then how many are in use

enum Command : uint8_t {
  kContextDelete = 2, kVerifyPolicy = 3, kContains = 4, kAdd = 5, kRemoveValue = 6, kRemoveType = 9,
  kCreate = 0x11, kFromExternalForm = 0x12, kExternalForm = 0x13, kVersion = 0x16, kGetVariable = 0x19,
  kCreateTracked = 0x24, kFromExternalFormTracked = 0x25, kSetData = 0x28, kGetData = 0x29,
  kGetInfo = 0x2e, kCreateWithFlags = 0x34,
};

struct Credential { uint32_t type, scope, size; uint8_t bytes[kCredentialMax]; };
struct Item { uint32_t key, size; uint8_t bytes[kItemMax]; };
struct Context {
  uint8_t id[16], seed[16];
  uint32_t number;  // 0: free
  pid_t owner;
  Credential credentials[kCredentials];
  Item items[kItems];
};
struct Store { shm::Lock lock; uint32_t last; Context contexts[kContexts]; };
Store* g_store;

// Reads a message's fields; `ok` stays false once one is missing.
struct Fields {
  const uint8_t* p;
  size_t left;
  bool ok = true;
  const uint8_t* take(size_t n) {
    if (!ok || left < n) { ok = false; return nullptr; }
    const uint8_t* at = p;
    p += n;
    left -= n;
    return at;
  }
  uint32_t u32() {
    uint32_t v = 0;
    if (const uint8_t* at = take(4)) memcpy(&v, at, 4);
    return v;
  }
};

// memset that stays although nothing reads the memory again.
void wipe(void* p, size_t n) {
  memset(p, 0, n);
  __asm__ volatile("" : : "r"(p) : "memory");
}

void forget(Context& c) { wipe(&c, sizeof c); }

Context* find(const uint8_t* id) {
  if (!id) return nullptr;
  for (Context& c : g_store->contexts)
    if (c.number && memcmp(c.id, id, sizeof c.id) == 0) return &c;
  return nullptr;
}

Context* create() {
  Context* free = nullptr;
  for (Context& c : g_store->contexts) {
    // A dead process's contexts go with it, and the password that one may hold.
    if (c.number && kill(c.owner, 0) != 0 && errno == ESRCH) forget(c);
    if (!c.number && !free) free = &c;
  }
  if (!free) return nullptr;
  if (getrandom(free->id, sizeof free->id, 0) != sizeof free->id ||
      getrandom(free->seed, sizeof free->seed, 0) != sizeof free->seed)
    return nullptr;
  if (++g_store->last == 0) ++g_store->last;
  free->number = g_store->last;
  free->owner = getpid();
  return free;
}

void put(std::vector<uint8_t>* out, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  out->insert(out->end(), b, b + n);
}
void put32(std::vector<uint8_t>* out, uint32_t v) { put(out, &v, 4); }

int32_t run(uint8_t cmd, Fields f, std::vector<uint8_t>* out) {
  if (cmd == kVersion) { out->push_back(1); return 0; }
  if (cmd == kCreate || cmd == kCreateTracked || cmd == kCreateWithFlags) {
    Context* c = create();
    if (!c) return kNoMemory;
    put(out, c->id, sizeof c->id);
    out->push_back(0);
    if (cmd != kCreate) put32(out, c->number);
    return 0;
  }
  if (cmd == kGetInfo) {
    if (f.u32() != 1) return kBadParameter;
    const bool known = find(f.take(16)) != nullptr;
    put32(out, known);
    put(out, "\0\0\0\0\0\0\0", 8);
    return 0;
  }
  if (cmd == kGetVariable) {
    if (f.u32() != kPoolVariable) return kNotFound;
    // LocalAuthentication makes room by throwing a context out when none is free. (The
    // second pool is for daemons that ask for it: none here, so nothing of it is in use.)
    uint16_t used = 0;
    for (const Context& c : g_store->contexts) used += c.number != 0;
    const uint16_t pools[13] = {kContexts, kContexts / 4, 0, used, 0};  // its readers take 26 bytes
    put(out, pools, sizeof pools);
    return 0;
  }
  switch (cmd) {
    case kContextDelete: case kVerifyPolicy: case kContains: case kAdd: case kRemoveValue:
    case kRemoveType: case kExternalForm: case kFromExternalForm: case kFromExternalFormTracked: case kSetData: case kGetData:
      break;
    default: return kUnsupported;
  }
  Context* c = find(f.take(16));
  if (cmd == kFromExternalForm || cmd == kFromExternalFormTracked) {
    put32(out, c != nullptr);
    out->push_back(0);
    if (cmd == kFromExternalFormTracked) put32(out, c ? c->number : 0);
    return 0;
  }
  if (!c) return kBadParameter;
  switch (cmd) {
    case kContextDelete: forget(*c); return 0;
    case kExternalForm: return 0;  // the form is the id itself, for a context there is
    case kVerifyPolicy: {
      const void* end = memchr(f.p, 0, f.left);
      if (!end) return kBadParameter;
      const std::string policy = reinterpret_cast<const char*>(f.p);
      if (policy != "DeviceOwnerAuthentication") {
        ILOG(kMissing, "acm: policy %s is not satisfied", policy.c_str());
        put32(out, 0);
        return 0;
      }
      // The Mac's owner is who knows the account's password.
      bool validated = false;
      for (const Credential& k : c->credentials)
        validated |= k.type == kPasscodeValidated || k.type == kPasscodeValidated2;
      put32(out, validated);
      const uint32_t requirement[5] = {kPasscodeValidated, validated ? 2u : 1u, 0, 4, 0};  // type, state, flags, data
      put(out, requirement, sizeof requirement);
      return 0;
    }
    case kAdd: case kRemoveValue: {
      const uint8_t* cred = f.take(0x20);
      if (!cred) return kBadParameter;
      uint32_t type, size;
      memcpy(&type, cred, 4);
      memcpy(&size, cred + 0x1c, 4);
      const uint8_t* bytes = f.take(size);
      const uint32_t scope = f.u32();
      if (!f.ok || !type || size > kCredentialMax) return kBadParameter;
      ILOG(kMissing, "acm: credential type %u scope %u, %u bytes, from %s", type, scope, size, g_exe_path);
      // A credential says that somebody was authenticated. On a Mac an entitlement decides who
      // may say so; here it is LocalAuthentication's daemon, by its path on the sealed volume.
      if (cmd == kAdd && strcmp(g_exe_path, kDaemon) != 0) return kNotPermitted;
      Credential* slot = nullptr;
      for (Credential& k : c->credentials) {
        const bool same = k.type == type && k.scope == scope && k.size == size && !memcmp(k.bytes, bytes, size);
        if (same && cmd == kRemoveValue) { wipe(&k, sizeof k); return 0; }
        if (same) return 0;
        if (!k.type && !slot) slot = &k;
      }
      if (cmd == kRemoveValue) return kNotFound;
      if (!slot) return kNoMemory;
      slot->type = type;
      slot->scope = scope;
      slot->size = size;
      memcpy(slot->bytes, bytes, size);
      return 0;
    }
    case kContains: case kRemoveType: {
      const uint32_t type = f.u32(), scope = f.u32();
      if (!f.ok) return kBadParameter;
      bool found = false;
      for (Credential& k : c->credentials) {
        if (!k.type || k.type != type || k.scope != scope) continue;
        found = true;
        if (cmd == kRemoveType) wipe(&k, sizeof k);
      }
      if (cmd == kContains) put32(out, found);
      return 0;
    }
    case kSetData: {
      const uint32_t key = f.u32(), size = f.u32();
      const uint8_t* bytes = f.take(size);
      if (!f.ok || !key || size > kItemMax) return kBadParameter;
      ILOG(kMissing, "acm: set data %u, %u bytes", key, size);
      Item* slot = nullptr;
      for (Item& i : c->items) {
        if (i.key == key) { slot = &i; break; }
        if (!i.key && !slot) slot = &i;
      }
      if (!slot) return kNoMemory;
      wipe(slot, sizeof *slot);
      if (!size) return 0;  // taken away
      slot->key = key;
      slot->size = size;
      memcpy(slot->bytes, bytes, size);
      return 0;
    }
    case kGetData: {
      const uint32_t key = f.u32();
      const uint8_t* property = f.take(1);
      if (!property || *property > 1) return kBadParameter;
      const uint8_t* bytes = nullptr;
      uint32_t size = 0;
      if (key == kSeed) { bytes = c->seed; size = sizeof c->seed; }
      for (const Item& i : c->items)
        if (key && i.key == key) { bytes = i.bytes; size = i.size; }
      ILOG(kMissing, "acm: get data %u property %d, %u bytes", key, *property, size);
      if (!bytes) return kNotFound;
      if (*property == 1) put32(out, size);
      else put(out, bytes, size);
      return 0;
    }
  }
  return kUnsupported;
}

}  // namespace

void init() { g_store = new (shm::alloc(sizeof(Store))) Store{}; }

int32_t command(const std::string& in, size_t room, std::vector<uint8_t>* out) {
  uint32_t magic = 0;
  if (in.size() < kHeader) return kBadParameter;
  memcpy(&magic, in.data(), 4);
  if (magic != kMagic) return kBadParameter;
  const uint8_t* b = reinterpret_cast<const uint8_t*>(in.data());
  int32_t r;
  {
    std::lock_guard<shm::Lock> hold(g_store->lock);
    r = run(b[4], Fields{b + kHeader, in.size() - kHeader}, out);
  }
  if (r) out->clear();
  if (out->size() > room) { out->clear(); r = kNoMemory; }
  // Never the fields: a credential may be a password.
  ILOG(kMissing, "acm: command %#x, %zu bytes -> %d, %zu of %zu", b[4], in.size() - kHeader, r, out->size(), room);
  return r;
}

}  // namespace idroid::acm
