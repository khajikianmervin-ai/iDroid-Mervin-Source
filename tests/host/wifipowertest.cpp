// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the Wi-Fi power switch in kernel/wifi.cpp (built for Android, run on the
// device or arm64 Linux via scripts/test-host.sh): SIOCSA80211 POWER is the guest's own
// choice, so POWER, STATE and ASSOCIATE_RESULT report it even while Android's radio keeps
// reporting another state, and a later host report does not undo it.
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/darwin.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"
#include "../../kernel/wifi.h"

namespace idroid {

uint32_t g_log_mask = 0;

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

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}

namespace trap {
bool net_en0_ipv4(uint32_t*, uint32_t*) { return false; }
}  // namespace trap

}  // namespace idroid

using namespace idroid;

namespace {

int g_failures = 0;

void check(bool cond, const char* what) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

// What SIOCSA80211/SIOCGA80211 take (kernel/wifi.cpp's A80211Req).
struct A80211Req {
  char ifname[16];
  uint32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  uint32_t pad;
  uint64_t req_data;
};
static_assert(sizeof(A80211Req) == 40);

constexpr uint32_t kSiocGA80211 = 0xc02869c9u;
constexpr uint32_t kSiocSA80211 = 0x802869c8u;

uint8_t* g_guest_mem = nullptr;

uint8_t* init_guest_mem() {
  const uint64_t hints[] = {vm::kGuestLo, vm::kGuestLo + (1ull << 32), vm::kGuestLo + (1ull << 33)};
  for (uint64_t hint : hints) {
    void* p = mmap(reinterpret_cast<void*>(hint), 1 << 20, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED && vm::range_in_guest(reinterpret_cast<uint64_t>(p), 1 << 20))
      return static_cast<uint8_t*>(p);
    if (p != MAP_FAILED) munmap(p, 1 << 20);
  }
  fprintf(stderr, "wifipowertest: mmap guest memory failed\n");
  exit(1);
}

trap::Sys a80211_get(uint32_t type, void* buf = nullptr, uint32_t len = 0,
                     int32_t* out_val = nullptr) {
  auto* req = reinterpret_cast<A80211Req*>(g_guest_mem);
  uint8_t* gbuf = g_guest_mem + 256;
  memset(req, 0, sizeof *req);
  memcpy(req->ifname, "en0", 4);
  req->req_type = type;
  req->req_len = len;
  req->req_data = buf ? reinterpret_cast<uint64_t>(gbuf) : 0;
  if (buf && len) memcpy(gbuf, buf, len);
  trap::Sys res{};
  check(wifi::handle_ioctl(0, kSiocGA80211, reinterpret_cast<uint64_t>(req), &res),
        "SIOCGA80211 handled");
  check(!res.err, "SIOCGA80211 succeeded");
  if (buf && len) memcpy(buf, gbuf, len);
  if (out_val) *out_val = req->req_val;
  return res;
}

trap::Sys a80211_set(uint32_t type, int32_t val = 0) {
  auto* req = reinterpret_cast<A80211Req*>(g_guest_mem);
  memset(req, 0, sizeof *req);
  memcpy(req->ifname, "en0", 4);
  req->req_type = type;
  req->req_val = val;
  trap::Sys res{};
  check(wifi::handle_ioctl(0, kSiocSA80211, reinterpret_cast<uint64_t>(req), &res),
        "SIOCSA80211 handled");
  check(!res.err, "SIOCSA80211 succeeded");
  return res;
}

// POWER's answer is {version, num_radios, state[4]} in req_data, not req_val.
uint32_t power_get() {
  uint32_t ans[6] = {};
  a80211_get(19, ans, sizeof ans);
  return ans[2];
}

void power_set(int32_t on) { a80211_set(19, on); }

// STATE (13) and ASSOCIATE_RESULT (21) answer in req_val.
int32_t query(uint32_t type) {
  int32_t val = 0;
  a80211_get(type, nullptr, 0, &val);
  return val;
}

}  // namespace

int main() {
  g_guest_mem = init_guest_mem();
  shm::init();
  wifi::init();
  wifi::enable();

  wifi::Report r{};
  r.powered = 1;
  r.associated = 1;
  r.rssi = -42;
  r.frequency = 5240;
  r.link_speed = 866;
  r.security = wifi::kSecWpa2Psk;
  r.ssid_len = 8;
  memcpy(r.ssid, "HomeWiFi", 8);
  wifi::report(r);

  check(power_get() == 1, "POWER reports Android's radio on before the guest sets it");
  check(query(13) == 4, "STATE is RUN while associated");

  power_set(0);
  check(power_get() == 0, "POWER reports the guest's off");
  check(query(13) == 0, "STATE is INIT with the guest's power off");
  check(query(21) == 2, "ASSOCIATE_RESULT fails with the guest's power off");

  wifi::report(r);
  check(power_get() == 0, "a later host report does not turn the guest's switch back on");

  power_set(1);
  check(power_get() == 1, "POWER reports on again");
  check(query(13) == 4, "STATE is RUN again");
  check(query(21) == 1, "ASSOCIATE_RESULT succeeds again");

  if (g_failures) {
    fprintf(stderr, "wifipowertest: %d failure(s)\n", g_failures);
    return 1;
  }
  printf("wifipowertest: ok\n");
  return 0;
}
