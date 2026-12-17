// SPDX-License-Identifier: GPL-3.0-or-later

// The processors and the memory the guest has: the host's, or fewer (--cores, --memory).
// Chosen once in main() before launchd forks, so every guest process inherits them.
//
// Cores are a limit that holds: the process may run on those processors only, the fastest of
// the host's, and what it forks inherits that. Memory is what the guest is told: nothing is set
// aside for a guest whose processes are the host's own, so nothing stops them at the limit. The
// guest sizes its caches by it, and hears of memory pressure as it nears it.
#pragma once

#include <sched.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>

namespace idroid::specs {

inline int g_cpus = 0;                  // 0: every processor of the host
inline int g_host_cpu[CPU_SETSIZE];     // with g_cpus, the host's number of each
inline uint64_t g_memory = 0;           // bytes; 0: the host's

inline int host_cpus() {
  static const int cached = [] {
    long n = sysconf(_SC_NPROCESSORS_CONF);
    return n < 1 ? 1 : n > CPU_SETSIZE ? CPU_SETSIZE : static_cast<int>(n);
  }();
  return cached;
}

inline uint64_t host_memory() {
  static const uint64_t cached = [] {
    struct sysinfo si {};
    sysinfo(&si);
    return static_cast<uint64_t>(si.totalram) * si.mem_unit;
  }();
  return cached;
}

inline int cpus() { return g_cpus ? g_cpus : host_cpus(); }
inline int host_cpu(int guest) { return g_cpus ? g_host_cpu[guest] : guest; }
inline uint64_t memory() { return g_memory ? g_memory : host_memory(); }

// The `count` fastest of `ncpu` processors by their highest frequencies, in the host's order.
// Equals go by number. Returns how many were chosen.
inline int fastest(const long* khz, int ncpu, int count, int* out) {
  count = std::clamp(count, 1, ncpu);
  int order[CPU_SETSIZE];
  for (int i = 0; i < ncpu; ++i) order[i] = i;
  std::stable_sort(order, order + ncpu, [&](int a, int b) { return khz[a] > khz[b]; });
  std::sort(order, order + count);
  std::copy(order, order + count, out);
  return count;
}

// Keeps this process, and what it starts, on the `count` fastest processors. False, with all of
// them left, where the host refuses.
inline bool limit_cores(int count) {
  const int n = host_cpus();
  if (count < 1) return false;
  if (count >= n) return true;
  static long khz[CPU_SETSIZE];
  for (int i = 0; i < n; ++i) {
    char path[96];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
    khz[i] = 0;
    if (FILE* f = fopen(path, "re")) {
      if (fscanf(f, "%ld", &khz[i]) != 1) khz[i] = 0;
      fclose(f);
    }
  }
  int chosen[CPU_SETSIZE];
  count = fastest(khz, n, count, chosen);
  cpu_set_t set;
  CPU_ZERO(&set);
  for (int i = 0; i < count; ++i) CPU_SET(chosen[i], &set);
  if (sched_setaffinity(0, sizeof set, &set) != 0) return false;
  std::copy(chosen, chosen + count, g_host_cpu);
  g_cpus = count;
  return true;
}

// Never more than the host has; at least 2 GiB, less than which macOS does not start with.
inline void limit_memory(uint64_t bytes) {
  bytes = std::max<uint64_t>(bytes, 2ull << 30);
  g_memory = bytes < host_memory() ? bytes : 0;
}

// Free memory as a percentage, as the guest sees it: the host's, or what is left of the limit
// where that is less.
inline int pressure_level(int host_percent, uint64_t used, uint64_t limit) {
  if (!limit) return host_percent;
  const int left = used >= limit ? 0 : static_cast<int>((limit - used) * 100 / limit);
  return std::min(host_percent, left);
}

}  // namespace idroid::specs
