// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the guest's processors and memory (--cores, --memory).
//   scripts/test-host.sh
#include <cstdio>

#include "../../kernel/cpu_topo.h"
#include "../../kernel/specs.h"

namespace specs = idroid::specs;
static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

int main() {
  int got[CPU_SETSIZE];
  // Snapdragon 8 Elite: six at 3.53 GHz, then two at 4.32.
  const long elite[8] = {3532800, 3532800, 3532800, 3532800, 3532800, 3532800, 4320000, 4320000};
  check(specs::fastest(elite, 8, 4, got) == 4 && got[0] == 0 && got[1] == 1 && got[2] == 6 && got[3] == 7,
        "the fastest first, equals by number, in the host's order");
  check(specs::fastest(elite, 8, 20, got) == 8 && got[7] == 7, "never more than there are");
  check(specs::fastest(elite, 8, 0, got) == 1 && got[0] == 6, "never none");
  const long unknown[4] = {};
  check(specs::fastest(unknown, 4, 2, got) == 2 && got[0] == 0 && got[1] == 1, "frequencies unknown");

  const uint64_t gib = 1ull << 30;
  check(specs::pressure_level(60, 5 * gib, 0) == 60, "no limit: the host's level");
  check(specs::pressure_level(60, 6 * gib, 8 * gib) == 25, "what is left of the limit");
  check(specs::pressure_level(10, 1 * gib, 8 * gib) == 10, "the host's where that is less");
  check(specs::pressure_level(60, 9 * gib, 8 * gib) == 0, "past the limit");

  specs::limit_memory(1ull << 50);
  check(specs::memory() == specs::host_memory(), "never more memory than the host has");
  if (specs::host_memory() > 2 * gib) {
    specs::limit_memory(1);
    check(specs::memory() == 2 * gib, "never too little to start with");
  }

  const int host = specs::host_cpus();
  check(specs::limit_cores(host) && specs::cpus() == host && specs::g_cpus == 0, "all of them is no limit");
  if (host > 2) {
    check(specs::limit_cores(2) && specs::cpus() == 2, "two processors");
    cpu_set_t now;
    CPU_ZERO(&now);
    sched_getaffinity(0, sizeof now, &now);
    check(CPU_COUNT(&now) == 2 && CPU_ISSET(specs::host_cpu(0), &now) && CPU_ISSET(specs::host_cpu(1), &now),
          "the process is kept to them");
    const auto& t = idroid::cpu_topo::info();
    check(t.total == 2 && t.p_cpus + t.e_cpus == 2, "the clusters add up to them");
  }
  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
