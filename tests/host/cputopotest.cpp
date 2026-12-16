// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of cpufreq list parsing and big.LITTLE perflevel classification.
//   scripts/test-host.sh
#include <cstdio>
#include <initializer_list>

#include "../../kernel/cpu_topo.h"

namespace idroid {
void logf(const char*, ...) {}
}  // namespace idroid

namespace cpu_topo = idroid::cpu_topo;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static cpu_topo::Policy make_policy(long max_khz, const char* list) {
  cpu_topo::Policy p{};
  p.max_khz = max_khz;
  CPU_ZERO(&p.mask);
  p.count = 0;
  cpu_topo::parse_cpu_list(list, &p.mask, &p.count);
  return p;
}

static bool has_exact_cpus(const cpu_set_t& set, std::initializer_list<int> want) {
  if (CPU_COUNT(&set) != static_cast<int>(want.size())) return false;
  for (int c : want) {
    if (!CPU_ISSET(c, &set)) return false;
  }
  return true;
}

int main() {
  // 1. parse_cpu_list: spaces, ranges, commas, duplicates, empty/whitespace
  {
    cpu_set_t s;
    CPU_ZERO(&s);
    int count = 0;
    cpu_topo::parse_cpu_list("  ", &s, &count);
    check(count == 0 && CPU_COUNT(&s) == 0, "parse_cpu_list empty");

    cpu_topo::parse_cpu_list("0 2-4,3, 6-7\n", &s, &count);
    check(count == 6 && has_exact_cpus(s, {0, 2, 3, 4, 6, 7}),
          "parse_cpu_list ranges spaces duplicates");
  }

  // 2. Exact 10% inclusive separation threshold (2,000,000 vs 2,200,000 kHz)
  {
    const cpu_topo::Policy p[] = {
        make_policy(2000000, "0-3"),
        make_policy(2200000, "4-7"),
    };
    const cpu_topo::Info r = cpu_topo::classify(8, p, 2);
    check(r.total == 8 && r.heterogeneous && r.p_cpus == 4 && r.e_cpus == 4,
          "exact 10% separation -> 2 levels");
    check(has_exact_cpus(r.e_mask, {0, 1, 2, 3}) && has_exact_cpus(r.p_mask, {4, 5, 6, 7}),
          "exact 10% masks");
  }

  // 3. Just below 10% separation (2,000,000 vs 2,199,999 kHz) -> single perflevel
  {
    const cpu_topo::Policy p[] = {
        make_policy(2000000, "0-3"),
        make_policy(2199999, "4-7"),
    };
    const cpu_topo::Info r = cpu_topo::classify(8, p, 2);
    check(r.total == 8 && !r.heterogeneous && r.p_cpus == 8 && r.e_cpus == 0,
          "below 10% separation -> 1 level");
    check(CPU_COUNT(&r.p_mask) == 0 && CPU_COUNT(&r.e_mask) == 0 &&
              has_exact_cpus(r.all_mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "below 10% fallback masks");
  }

  // 4. Exact 5% E-cluster tolerance (1,000,000 and 1,050,000 grouped together as E)
  {
    const cpu_topo::Policy p[] = {
        make_policy(1000000, "0-1"),
        make_policy(1050000, "2-3"),
        make_policy(2000000, "4-7"),
    };
    const cpu_topo::Info r = cpu_topo::classify(8, p, 3);
    check(r.heterogeneous && r.e_cpus == 4 && r.p_cpus == 4 &&
              has_exact_cpus(r.e_mask, {0, 1, 2, 3}) && has_exact_cpus(r.p_mask, {4, 5, 6, 7}),
          "exact 5% tolerance groups both E clusters");
  }

  // 5. Just above 5% (1,000,000 vs 1,050,001) -> 1,050,001 treated as Performance
  {
    const cpu_topo::Policy p[] = {
        make_policy(1000000, "0-1"),
        make_policy(1050001, "2-3"),
        make_policy(2000000, "4-7"),
    };
    const cpu_topo::Info r = cpu_topo::classify(8, p, 3);
    check(r.heterogeneous && r.e_cpus == 2 && r.p_cpus == 6 &&
              has_exact_cpus(r.e_mask, {0, 1}) && has_exact_cpus(r.p_mask, {2, 3, 4, 5, 6, 7}),
          "above 5% splits middle cluster to P");
  }

  // 6. Exynos 2400e 4-cluster 10-core layout (SM-S731N)
  {
    const cpu_topo::Policy p[] = {
        make_policy(1959000, "0 1 2 3"),
        make_policy(2592000, "4 5 6"),
        make_policy(2900000, "7 8"),
        make_policy(3207000, "9"),
    };
    const cpu_topo::Info r = cpu_topo::classify(10, p, 4);
    check(r.total == 10 && r.heterogeneous && r.p_cpus == 6 && r.e_cpus == 4,
          "Exynos 2400e 4-cluster -> 6 P / 4 E");
    check(has_exact_cpus(r.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r.p_mask, {4, 5, 6, 7, 8, 9}),
          "Exynos 2400e exact E/P masks");
  }

  // 7. Fallbacks: 0 policies, 1 policy, incomplete partition, overlapping policies
  {
    const cpu_topo::Info r0 = cpu_topo::classify(8, nullptr, 0);
    check(r0.total == 8 && !r0.heterogeneous && r0.p_cpus == 8 && r0.e_cpus == 0,
          "0 policies -> homogeneous fallback");

    const cpu_topo::Policy p1[] = {make_policy(2400000, "0-7")};
    const cpu_topo::Info r1 = cpu_topo::classify(8, p1, 1);
    check(r1.total == 8 && !r1.heterogeneous && r1.p_cpus == 8 && r1.e_cpus == 0,
          "1 policy -> homogeneous fallback");

    const cpu_topo::Policy pinc[] = {
        make_policy(1800000, "0-3"),
        make_policy(2600000, "4-5"),
    };
    const cpu_topo::Info rinc = cpu_topo::classify(8, pinc, 2);
    check(rinc.total == 8 && !rinc.heterogeneous && rinc.p_cpus == 8 && rinc.e_cpus == 0 &&
              CPU_COUNT(&rinc.p_mask) == 0 && CPU_COUNT(&rinc.e_mask) == 0,
          "incomplete partition -> homogeneous fallback");

    const cpu_topo::Policy pov[] = {
        make_policy(1800000, "0-3"),
        make_policy(2600000, "3-7"),
    };
    const cpu_topo::Info rov = cpu_topo::classify(8, pov, 2);
    check(rov.total == 8 && !rov.heterogeneous && rov.p_cpus == 8 && rov.e_cpus == 0 &&
              CPU_COUNT(&rov.p_mask) == 0 && CPU_COUNT(&rov.e_mask) == 0,
          "overlapping partition -> homogeneous fallback");
  }

  // 8. Live host/device init() invariants
  {
    const cpu_topo::Info& live = cpu_topo::info();
    check(live.total >= 1 && live.p_cpus + live.e_cpus == live.total,
          "live p_cpus + e_cpus == total");
    check(CPU_COUNT(&live.all_mask) == live.total, "live all_mask count == total");
    if (live.heterogeneous) {
      check(live.p_cpus > 0 && live.e_cpus > 0 &&
                CPU_COUNT(&live.p_mask) == live.p_cpus &&
                CPU_COUNT(&live.e_mask) == live.e_cpus,
            "live heterogeneous counts match masks");
    } else {
      check(live.p_cpus == live.total && live.e_cpus == 0 &&
                CPU_COUNT(&live.p_mask) == 0 && CPU_COUNT(&live.e_mask) == 0,
            "live homogeneous fallback invariants");
    }
    printf("cputopotest: live total=%d heterogeneous=%d p=%d e=%d\n", live.total,
           live.heterogeneous ? 1 : 0, live.p_cpus, live.e_cpus);
  }

  // 9. qos_max_parallelism (BSDTHREAD_CTL_QOS_MAX_PARALLELISM)
  {
    const cpu_topo::Policy p26[] = {
        make_policy(3628800, "0-5"),
        make_policy(4608000, "6-7"),
    };
    const cpu_topo::Info het = cpu_topo::classify(8, p26, 2);
    check(cpu_topo::qos_max_parallelism(het, 0, 0x3) == 2,
          "het 2P+6E realtime returns p_cpus");
    check(cpu_topo::qos_max_parallelism(het, 0, 0x2) == 2,
          "het 2P+6E realtime physical returns p_cpus");
    check(cpu_topo::qos_max_parallelism(het, 0, 0x6) == -2 &&
              cpu_topo::qos_max_parallelism(het, 0, 0x7) == -2,
          "het 2P+6E realtime cluster-shared returns ENOTSUP (-2)");
    check(cpu_topo::qos_max_parallelism(het, 1, 0x1) == 6 &&
              cpu_topo::qos_max_parallelism(het, 2, 0x1) == 6,
          "het 2P+6E maintenance/background return e_cpus");
    check(cpu_topo::qos_max_parallelism(het, 3, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(het, 4, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(het, 5, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(het, 6, 0x1) == 8,
          "het 2P+6E utility..user_interactive return total");
    check(cpu_topo::qos_max_parallelism(het, 2, 0x5) == -2 &&
              cpu_topo::qos_max_parallelism(het, 3, 0x5) == -2 &&
              cpu_topo::qos_max_parallelism(het, 6, 0x4) == -2,
          "het 2P+6E cluster-shared returns ENOTSUP (-2)");

    const cpu_topo::Info hom = cpu_topo::classify(8, nullptr, 0);
    check(cpu_topo::qos_max_parallelism(hom, 0, 0x3) == 8 &&
              cpu_topo::qos_max_parallelism(hom, 1, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(hom, 6, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(hom, 6, 0x5) == -2,
          "hom 8-core returns total and cluster-shared ENOTSUP (-2)");

    check(cpu_topo::qos_max_parallelism(het, 0, 0x8) == -1 &&
              cpu_topo::qos_max_parallelism(het, 1, 0x2) == -1 &&
              cpu_topo::qos_max_parallelism(het, 0, 0x1) == -1 &&
              cpu_topo::qos_max_parallelism(het, 7, 0x1) == -1,
          "invalid flags or qos return -1");
  }

  // 10. Real 8-core layouts (3-cluster 4+3+1, 2+6, 1+3+2+2) and hotplugged-offline cores
  {
    auto make_mask = [](const char* list) {
      cpu_set_t s;
      CPU_ZERO(&s);
      int n = 0;
      cpu_topo::parse_cpu_list(list, &s, &n);
      return s;
    };

    // 3-cluster 4E + 3M + 1P (typical Snapdragon 8 Gen 1 / 8+ Gen 1)
    const cpu_topo::Policy p431[] = {
        make_policy(1804800, "0-3"),
        make_policy(2496000, "4-6"),
        make_policy(3000000, "7"),
    };
    const cpu_topo::Info r431 = cpu_topo::classify(8, p431, 3);
    check(r431.total == 8 && r431.heterogeneous && r431.p_cpus == 4 && r431.e_cpus == 4 &&
              has_exact_cpus(r431.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r431.p_mask, {4, 5, 6, 7}),
          "3-cluster 4+3+1 -> 4 P / 4 E");

    // 3-cluster with hotplugged-offline prime core (policy7 vanished, online 0-6)
    const cpu_set_t online_0_6 = make_mask("0-6");
    const cpu_topo::Info r431_off = cpu_topo::classify(8, p431, 2, &online_0_6);
    check(r431_off.total == 8 && r431_off.heterogeneous && r431_off.p_cpus == 4 &&
              r431_off.e_cpus == 4 && has_exact_cpus(r431_off.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r431_off.p_mask, {4, 5, 6, 7}) &&
              has_exact_cpus(r431_off.all_mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "3-cluster with offline prime CPU 7 preserves 4 P / 4 E and full masks");

    // 2P + 6E layout (Snapdragon 8 Elite / Oryon) with one P-core offline
    const cpu_topo::Policy p26_off[] = {
        make_policy(3532800, "0-5"),
        make_policy(4320000, "6"),
    };
    const cpu_topo::Info r26_off = cpu_topo::classify(8, p26_off, 2, &online_0_6);
    check(r26_off.total == 8 && r26_off.heterogeneous && r26_off.p_cpus == 2 &&
              r26_off.e_cpus == 6 && has_exact_cpus(r26_off.e_mask, {0, 1, 2, 3, 4, 5}) &&
              has_exact_cpus(r26_off.p_mask, {6, 7}),
          "2+6 with offline CPU 7 preserves 2 P / 6 E");

    // 1+3+2+2 layout (Snapdragon 8 Gen 3 / SM8650: 2 E + 2 M + 3 B + 1 Prime)
    const cpu_topo::Policy p1322[] = {
        make_policy(2265600, "0-1"),
        make_policy(2956800, "2-3"),
        make_policy(3148800, "4-6"),
        make_policy(3302400, "7"),
    };
    const cpu_topo::Info r1322 = cpu_topo::classify(8, p1322, 4);
    check(r1322.total == 8 && r1322.heterogeneous && r1322.p_cpus == 6 && r1322.e_cpus == 2 &&
              has_exact_cpus(r1322.e_mask, {0, 1}) &&
              has_exact_cpus(r1322.p_mask, {2, 3, 4, 5, 6, 7}),
          "1+3+2+2 -> 6 P / 2 E");

    // 1+3+2+2 with offline prime CPU 7
    const cpu_topo::Info r1322_off = cpu_topo::classify(8, p1322, 3, &online_0_6);
    check(r1322_off.total == 8 && r1322_off.heterogeneous && r1322_off.p_cpus == 6 &&
              r1322_off.e_cpus == 2 && has_exact_cpus(r1322_off.e_mask, {0, 1}) &&
              has_exact_cpus(r1322_off.p_mask, {2, 3, 4, 5, 6, 7}),
          "1+3+2+2 with offline CPU 7 preserves 6 P / 2 E");

    // Missing an ONLINE CPU still falls back to homogeneous even when online mask is passed
    const cpu_set_t online_all = make_mask("0-7");
    const cpu_topo::Info r_miss_online = cpu_topo::classify(8, p431, 2, &online_all);
    check(!r_miss_online.heterogeneous && r_miss_online.p_cpus == 8 && r_miss_online.e_cpus == 0 &&
              CPU_COUNT(&r_miss_online.p_mask) == 0 && CPU_COUNT(&r_miss_online.e_mask) == 0,
          "missing online CPU -> homogeneous fallback");

    // Offline E-core via affected_cpus fallback stays out of e_mask
    const cpu_set_t online_no_3 = make_mask("0-2,4-7");
    const cpu_topo::Policy p_aff[] = {
        make_policy(1800000, "0-2"),
        make_policy(2600000, "4-7"),
    };
    const cpu_topo::Info r_aff = cpu_topo::classify(8, p_aff, 2, &online_no_3);
    check(r_aff.total == 8 && r_aff.heterogeneous && r_aff.e_cpus == 3 && r_aff.p_cpus == 5 &&
              has_exact_cpus(r_aff.e_mask, {0, 1, 2}) &&
              has_exact_cpus(r_aff.p_mask, {3, 4, 5, 6, 7}),
          "offline E-core uncovered by affected_cpus stays out of e_mask");
  }

  // 11. Out-of-range policies (>= ncpu) are ignored and freq sources are never mixed
  {
    // Policy with CPUs all >= ncpu must not skew min_khz/max_khz.
    const cpu_topo::Policy p_oor_lo[] = {
        make_policy(1800000, "0-3"),
        make_policy(2800000, "4-7"),
        make_policy(500000, "8-9"),
    };
    const cpu_topo::Info r_oor_lo = cpu_topo::classify(8, p_oor_lo, 3);
    check(r_oor_lo.heterogeneous && r_oor_lo.e_cpus == 4 && r_oor_lo.p_cpus == 4 &&
              has_exact_cpus(r_oor_lo.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r_oor_lo.p_mask, {4, 5, 6, 7}),
          "out-of-range low-freq policy (>= ncpu) ignored in min_khz/max_khz");

    const cpu_topo::Policy p_oor_hom[] = {
        make_policy(2000000, "0-3"),
        make_policy(3500000, "4-7"),
    };
    const cpu_topo::Info r_oor_hom = cpu_topo::classify(4, p_oor_hom, 2);
    check(!r_oor_hom.heterogeneous && r_oor_hom.p_cpus == 4 && r_oor_hom.e_cpus == 0,
          "out-of-range high-freq policy (>= ncpu) does not trigger false heterogeneous split");

    auto make_raw = [](long ci_khz, long sc_khz, const char* list) {
      cpu_topo::RawPolicy rp{};
      rp.cpuinfo_khz = ci_khz;
      rp.scaling_khz = sc_khz;
      CPU_ZERO(&rp.mask);
      rp.count = 0;
      cpu_topo::parse_cpu_list(list, &rp.mask, &rp.count);
      return rp;
    };

    // Uniform cpuinfo_max_freq preferred over throttled scaling_max_freq.
    const cpu_topo::RawPolicy raw_ci[] = {
        make_raw(1800000, 1200000, "0-3"),
        make_raw(2800000, 1300000, "4-7"),
    };
    cpu_topo::Policy resolved[16]{};
    int n = cpu_topo::resolve_policy_freqs(raw_ci, 2, resolved, 16);
    check(n == 2 && resolved[0].max_khz == 1800000 && resolved[1].max_khz == 2800000,
          "resolve_policy_freqs uses cpuinfo_max_freq uniformly when available");

    // Partial cpuinfo_max_freq falls back uniformly to scaling_max_freq (no mixing).
    const cpu_topo::RawPolicy raw_partial[] = {
        make_raw(1800000, 1500000, "0-3"),
        make_raw(0, 2400000, "4-7"),
    };
    n = cpu_topo::resolve_policy_freqs(raw_partial, 2, resolved, 16);
    check(n == 2 && resolved[0].max_khz == 1500000 && resolved[1].max_khz == 2400000,
          "resolve_policy_freqs falls back uniformly to scaling_max_freq without mixing");

    // All cpuinfo_max_freq missing -> uniform scaling_max_freq.
    const cpu_topo::RawPolicy raw_sc[] = {
        make_raw(0, 1800000, "0-3"),
        make_raw(0, 2800000, "4-7"),
    };
    n = cpu_topo::resolve_policy_freqs(raw_sc, 2, resolved, 16);
    check(n == 2 && resolved[0].max_khz == 1800000 && resolved[1].max_khz == 2800000,
          "resolve_policy_freqs uses scaling_max_freq when cpuinfo_max_freq unavailable");

    // Disjoint sources (one only cpuinfo, one only scaling) must never be mixed.
    const cpu_topo::RawPolicy raw_disjoint[] = {
        make_raw(1800000, 0, "0-3"),
        make_raw(0, 2800000, "4-7"),
    };
    n = cpu_topo::resolve_policy_freqs(raw_disjoint, 2, resolved, 16);
    const cpu_topo::Info r_disjoint = cpu_topo::classify(8, resolved, n);
    check(n == 1 && !r_disjoint.heterogeneous,
          "resolve_policy_freqs never mixes disjoint cpuinfo/scaling sources");
  }

  printf("cputopotest: %s\n", failures == 0 ? "PASS" : "FAIL");
  return failures == 0 ? 0 : 1;
}
