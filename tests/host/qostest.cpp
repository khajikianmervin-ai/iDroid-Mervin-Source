// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Darwin QoS/BG/RT scheduling policy, RLIMIT_NICE clamping, E-core pinning
// thresholds, and Darwin ABI priority/spawn/role/task_policy decoders (kernel/qos_policy.h).
//   scripts/test-host.sh
#include <sched.h>
#include <sys/resource.h>

#include <cerrno>
#include <cstdio>

#include "../../kernel/qos_policy.h"

namespace idroid {
void logf(const char*, ...) {}
}  // namespace idroid

namespace cpu_topo = idroid::cpu_topo;
namespace qos = idroid::qos_policy;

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

int main() {
  // 1. min_nice_from_rlimit
  {
    check(qos::min_nice_from_rlimit(RLIM_INFINITY) == -20, "RLIM_INFINITY -> -20");
    check(qos::min_nice_from_rlimit(40) == -20, "RLIMIT_NICE 40 -> -20");
    check(qos::min_nice_from_rlimit(50) == -20, "RLIMIT_NICE >40 clamped to -20");
    check(qos::min_nice_from_rlimit(28) == -8, "RLIMIT_NICE 28 -> -8");
    check(qos::min_nice_from_rlimit(24) == -4, "RLIMIT_NICE 24 -> -4");
    check(qos::min_nice_from_rlimit(20) == 0, "RLIMIT_NICE 20 -> 0");
    check(qos::min_nice_from_rlimit(10) == 10, "RLIMIT_NICE 10 -> 10");
    check(qos::min_nice_from_rlimit(0) == 20, "RLIMIT_NICE 0 -> 20 (disables raising)");
  }

  // Build representative topologies.
  const cpu_topo::Policy p44[] = {
      make_policy(1800000, "0-3"),
      make_policy(2800000, "4-7"),
  };
  const cpu_topo::Info topo_4p4e = cpu_topo::classify(8, p44, 2);

  const cpu_topo::Policy p26[] = {
      make_policy(3532800, "0-5"),
      make_policy(4320000, "6-7"),
  };
  const cpu_topo::Info topo_2p6e = cpu_topo::classify(8, p26, 2);

  const cpu_topo::Policy p1322[] = {
      make_policy(2265600, "0-1"),
      make_policy(2956800, "2-3"),
      make_policy(3148800, "4-6"),
      make_policy(3302400, "7"),
  };
  const cpu_topo::Info topo_6p2e = cpu_topo::classify(8, p1322, 4);
  const cpu_topo::Info topo_hom = cpu_topo::classify(8, nullptr, 0);

  // 2. E-core pinning eligibility threshold (heterogeneous && e_cpus >= 3)
  {
    check(qos::can_pin_e(topo_4p4e), "4P+4E allows E-core pinning");
    check(qos::can_pin_e(topo_2p6e), "2P+6E allows E-core pinning");
    check(!qos::can_pin_e(topo_6p2e), "6P+2E (2 E-cores) refuses E-core pinning");
    check(!qos::can_pin_e(topo_hom), "homogeneous topology refuses E-core pinning");
  }

  // 3. QoS mapping on 4P+4E with full Android RLIMIT_NICE (-20)
  {
    auto eval = [&](qos::ThreadSchedState st, bool proc_bg = false) {
      return qos::eval_sched(st, proc_bg, topo_4p4e, 0, -20);
    };

    const auto d0 = eval({0, 0, false, false});
    check(d0.nice == 0 && !d0.pin_e, "unspecified -> nice 0, unpinned");

    const auto d1 = eval({1, 0, false, false});
    check(d1.nice == 6 && d1.pin_e, "maintenance -> nice +6, E-pinned");

    const auto d2 = eval({2, 0, false, false});
    check(d2.nice == 6 && d2.pin_e, "background -> nice +6, E-pinned");

    const auto d3 = eval({3, 0, false, false});
    check(d3.nice == 2 && !d3.pin_e, "utility -> nice +2, never pinned");

    const auto d4 = eval({4, 0, false, false});
    check(d4.nice == 0 && !d4.pin_e, "default -> nice 0, unpinned");

    const auto d5 = eval({5, 0, false, false});
    check(d5.nice == 0 && !d5.pin_e, "user_initiated -> nice 0, unpinned");

    const auto d6 = eval({6, 0, false, false});
    check(d6.nice == -4 && !d6.pin_e, "user_interactive -> nice -4, never P-pinned");

    // thread_bg and proc_bg_clamp constrain even high base_qos unless overridden or RT.
    const auto tbg = eval({6, 0, true, false});
    check(tbg.nice == 6 && tbg.pin_e, "thread_bg clamps base QoS to +6 and E-pinned");

    const auto pbg = eval({5, 0, false, false}, true);
    check(pbg.nice == 6 && pbg.pin_e, "proc_bg_clamp clamps process thread to +6 and E-pinned");

    // Utility+ override lifts BG, thread_bg, and proc_bg_clamp and restores all_mask.
    const auto ov_bg2 = eval({2, 2, false, false});
    check(ov_bg2.nice == 6 && ov_bg2.pin_e, "BG override (<=2) stays +6 and E-pinned");

    const auto ov_u = eval({2, 3, false, false});
    check(ov_u.nice == 2 && !ov_u.pin_e, "Utility override lifts BG to +2 and unpins");

    const auto ov_def = eval({2, 4, true, false}, true);
    check(ov_def.nice == 0 && !ov_def.pin_e, "Default override lifts BG/thread_bg/proc_bg to 0 and unpins");

    const auto ov_ui = eval({1, 5, false, false}, true);
    check(ov_ui.nice == 0 && !ov_ui.pin_e, "UserInitiated override lifts Maint/proc_bg to 0 and unpins");

    const auto ov_int = eval({2, 6, true, false}, true);
    check(ov_int.nice == -4 && !ov_int.pin_e, "UserInteractive override lifts BG to -4 and unpins");

    // Override never demotes a non-BG thread whose base QoS is higher.
    const auto ov_nodemote = eval({6, 3, false, false});
    check(ov_nodemote.nice == -4 && !ov_nodemote.pin_e, "Utility override does not demote Interactive base");

    const auto ov_nodemote_unspec = eval({0, 3, false, false});
    check(ov_nodemote_unspec.nice == 0 && !ov_nodemote_unspec.pin_e,
          "Utility override does not demote unspecified/default base");

    // RT policy takes precedence over BG/proc_bg/override and stays unpinned.
    const auto rt = eval({2, 0, true, true}, true);
    check(rt.nice == -8 && !rt.pin_e, "rt_policy -> nice -8 and unpinned even under BG clamp");
  }

  // 4. 2-E-core SoC (6P+2E) and homogeneous never hard-pin BG
  {
    const auto d_2e = qos::eval_sched({2, 0, true, false}, true, topo_6p2e, 0, -20);
    check(d_2e.nice == 6 && !d_2e.pin_e, "6P+2E keeps BG at nice +6 without E-pinning");

    const auto d_hom = qos::eval_sched({2, 0, true, false}, true, topo_hom, 0, -20);
    check(d_hom.nice == 6 && !d_hom.pin_e, "homogeneous keeps BG at nice +6 without E-pinning");
  }

  // 5. min_nice and Linux nice [-20, 19] clamping
  {
    const auto r20_int = qos::eval_sched({6, 0, false, false}, false, topo_4p4e, 0, 0);
    check(r20_int.nice == 0, "RLIMIT_NICE 20 clamps Interactive (-4) to 0");

    const auto r20_rt = qos::eval_sched({4, 0, false, true}, false, topo_4p4e, 0, 0);
    check(r20_rt.nice == 0, "RLIMIT_NICE 20 clamps RT (-8) to 0");

    const auto r22_int = qos::eval_sched({6, 0, false, false}, false, topo_4p4e, 0, -2);
    check(r22_int.nice == -2, "RLIMIT_NICE 22 clamps Interactive (-4) to -2");

    const auto r24_int = qos::eval_sched({6, 0, false, false}, false, topo_4p4e, 0, -4);
    const auto r24_rt = qos::eval_sched({4, 0, false, true}, false, topo_4p4e, 0, -4);
    check(r24_int.nice == -4 && r24_rt.nice == -4, "RLIMIT_NICE 24 allows -4 and clamps RT to -4");

    const auto hi = qos::eval_sched({2, 0, false, false}, false, topo_4p4e, 15, -20);
    check(hi.nice == 19, "base +15 with BG (+6) clamps to 19");

    const auto lo = qos::eval_sched({4, 0, false, true}, false, topo_4p4e, -15, -20);
    check(lo.nice == -20, "base -15 with RT (-8) clamps to -20");

    // base_nice < min_nice (e.g. RLIMIT_NICE=0 -> min_nice=20, or base=-5 with min_nice=0):
    // eval_sched must clamp against min(base_nice, min_nice) and never unexpectedly raise nice.
    const auto lim0_def = qos::eval_sched({4, 0, false, false}, false, topo_4p4e, 0, 20);
    const auto lim0_util = qos::eval_sched({3, 0, false, false}, false, topo_4p4e, 0, 20);
    const auto lim0_bg = qos::eval_sched({2, 0, false, false}, false, topo_4p4e, 0, 20);
    const auto lim0_int = qos::eval_sched({6, 0, false, false}, false, topo_4p4e, 0, 20);
    const auto lim0_rt = qos::eval_sched({4, 0, false, true}, false, topo_4p4e, 0, 20);
    check(lim0_def.nice == 0 && lim0_util.nice == 2 && lim0_bg.nice == 6 &&
              lim0_int.nice == 0 && lim0_rt.nice == 0,
          "RLIMIT_NICE=0 (min_nice=20 > base_nice=0) never raises nice above base");

    const auto neg_def = qos::eval_sched({4, 0, false, false}, false, topo_4p4e, -5, 0);
    const auto neg_bg = qos::eval_sched({2, 0, false, false}, false, topo_4p4e, -5, 0);
    const auto neg_int = qos::eval_sched({6, 0, false, false}, false, topo_4p4e, -5, 0);
    check(neg_def.nice == -5 && neg_bg.nice == 1 && neg_int.nice == -5,
          "base_nice=-5 < min_nice=0 preserves base_nice without raising to 0");

    // Cross-process bg_clamp transitions (0 -> 1 -> 0) clamp and restore nice & affinity.
    const auto fg0 = qos::eval_sched({5, 0, false, false}, false, topo_4p4e, 0, -20);
    const auto bg1 = qos::eval_sched({5, 0, false, false}, true, topo_4p4e, 0, -20);
    const auto fg1 = qos::eval_sched({5, 0, false, false}, false, topo_4p4e, 0, -20);
    check(fg0.nice == 0 && !fg0.pin_e && bg1.nice == 6 && bg1.pin_e &&
              fg1.nice == 0 && !fg1.pin_e,
          "proc_bg_clamp 0 -> 1 -> 0 pins/unpins and restores nice");
  }

  // 6. pthread_priority_t encode/decode round-trip and flag tolerance
  {
    check(qos::decode_pthread_priority_qos(0) == 0, "pp 0 -> unspecified");
    check(qos::encode_pthread_priority_qos(0) == 0, "encode 0 -> 0");
    bool rt_ok = true;
    for (uint8_t q = 1; q <= 6; ++q) {
      const uint32_t enc = qos::encode_pthread_priority_qos(q);
      if (qos::decode_pthread_priority_qos(enc) != q) rt_ok = false;
      if (qos::decode_pthread_priority_qos(enc | 0x80000000ull | 0x08000000ull) != q) rt_ok = false;
    }
    check(rt_ok, "pthread_priority_t QoS 1..6 encode/decode with OVERCOMMIT/COOPERATIVE flags");
    check(qos::decode_pthread_priority_qos(0x02000000ull) == 0, "EVENT_MANAGER without QoS bits -> 0");
    check(qos::decode_pthread_priority_qos(1ull << (8 + 6)) == 0, "out-of-range QoS bit -> 0");
  }

  // 7. bsdthread_create flags QoS extraction
  {
    constexpr uint32_t kCustom = 0x01000000u;
    constexpr uint32_t kSetSched = 0x02000000u;
    constexpr uint32_t kQosClass = 0x08000000u;
    check(qos::decode_bsdthread_create_qos(kCustom) == 0, "bsdthread_create CUSTOM only -> 0");
    check(qos::decode_bsdthread_create_qos(kCustom | kSetSched | (1u << 16) | 31u) == 0,
          "bsdthread_create SETSCHED without QOSCLASS -> 0");
    check(qos::decode_bsdthread_create_qos(kCustom | kQosClass | qos::encode_pthread_priority_qos(2)) == 2,
          "bsdthread_create QOSCLASS Background -> 2");
    check(qos::decode_bsdthread_create_qos(kCustom | kQosClass | qos::encode_pthread_priority_qos(6)) == 6,
          "bsdthread_create QOSCLASS UserInteractive -> 6");
  }

  // 8. posix_spawn psa_apptype, PRIO_DARWIN_ROLE, and TASK_BASE_QOS_POLICY decoders
  {
    check(qos::decode_spawn_apptype_bg(0x500), "psa_apptype DAEMON_BACKGROUND (0x500) -> bg_clamp");
    check(qos::decode_spawn_apptype_bg(0x501), "psa_apptype DAEMON_BACKGROUND with low flags -> bg_clamp");
    check(!qos::decode_spawn_apptype_bg(0x600), "psa_apptype DAEMON_ADAPTIVE (0x600) -> not clamped");
    check(!qos::decode_spawn_apptype_bg(0x100) && !qos::decode_spawn_apptype_bg(0x300) &&
              !qos::decode_spawn_apptype_bg(0x400) && !qos::decode_spawn_apptype_bg(0),
          "psa_apptype app/standard/interactive/default -> not clamped");

    check(qos::decode_darwin_role_bg(qos::kDarwinRoleDarwinBg), "PRIO_DARWIN_ROLE_DARWIN_BG (6) -> bg_clamp");
    check(!qos::decode_darwin_role_bg(qos::kDarwinRoleDefault) &&
              !qos::decode_darwin_role_bg(qos::kDarwinRoleUiFocal) &&
              !qos::decode_darwin_role_bg(qos::kDarwinRoleUi) &&
              !qos::decode_darwin_role_bg(qos::kDarwinRoleNonUi) &&
              !qos::decode_darwin_role_bg(qos::kDarwinRoleUiNonFocal),
          "non-BG PRIO_DARWIN_ROLE values -> not clamped");

    // Role validation ([0, 7]) and PRIO_DARWIN_THREAD/PROCESS value validation (0 or 0x1000).
    bool roles_ok = true;
    for (int32_t r = 0; r <= 7; ++r) {
      if (!qos::valid_darwin_role(r)) roles_ok = false;
    }
    check(roles_ok && !qos::valid_darwin_role(-1) && !qos::valid_darwin_role(8) &&
              !qos::valid_darwin_role(256) && !qos::valid_darwin_role(262),
          "valid_darwin_role accepts only [0, 7]");
    check(qos::valid_darwin_bg_prio(0) && qos::valid_darwin_bg_prio(qos::kPrioDarwinBg) &&
              !qos::valid_darwin_bg_prio(1) && !qos::valid_darwin_bg_prio(-1) &&
              !qos::valid_darwin_bg_prio(0x1001) && !qos::valid_darwin_bg_prio(0x2000),
          "valid_darwin_bg_prio accepts only 0 or PRIO_DARWIN_BG (0x1000)");

    // THREAD_BACKGROUND_POLICY ABI uses 0x1000 (PRIO_DARWIN_BG) / 0, not boolean 1.
    check(qos::decode_thread_bg_policy(0x1000u) && !qos::decode_thread_bg_policy(0u) &&
              !qos::decode_thread_bg_policy(1u) && !qos::decode_thread_bg_policy(0x1001u),
          "decode_thread_bg_policy requires exact 0x1000");
    check(qos::encode_thread_bg_policy(true) == 0x1000u &&
              qos::encode_thread_bg_policy(false) == 0u,
          "encode_thread_bg_policy returns 0x1000 or 0");

    // 4-bit Proc::bg_clamp source mask: independent BG sources never clobber one another.
    uint8_t mask = 0;
    mask = qos::update_bg_mask(mask, qos::kBgProcess, true);
    mask = qos::update_bg_mask(mask, qos::kBgRole, true);
    mask = qos::update_bg_mask(mask, qos::kBgSuppression, true);
    mask = qos::update_bg_mask(mask, qos::kBgBaseQos, true);
    check(mask == 0x0fu, "all 4 bg_clamp source bits are distinct");
    mask = qos::update_bg_mask(mask, qos::kBgProcess, false);
    check(mask != 0 && (mask & qos::kBgProcess) == 0 && (mask & qos::kBgRole) != 0,
          "clearing PRIO_DARWIN_PROCESS keeps kBgRole/suppression/base_qos active");
    mask = qos::update_bg_mask(mask, qos::kBgRole, false);
    mask = qos::update_bg_mask(mask, qos::kBgSuppression, false);
    check(mask == qos::kBgBaseQos, "clearing role + suppression leaves kBgBaseQos intact");
    mask = qos::update_bg_mask(mask, qos::kBgBaseQos, false);
    check(mask == 0, "clearing final BG source bit un-clamps process");

    bool bg = false;
    check(qos::decode_task_base_qos_bg(0x00FF0006u, 0x00FE0006u, &bg) && bg,
          "TASK_BASE_QOS_POLICY throughput TIER_5 -> bg_clamp");
    check(qos::decode_task_base_qos_bg(0, 0x00FE0006u, &bg) && bg,
          "TASK_BASE_QOS_POLICY throughput TIER_5 only -> bg_clamp");
    bg = true;
    check(!qos::decode_task_base_qos_bg(0x00FF0006u, 0, &bg) && bg,
          "TASK_BASE_QOS_POLICY latency TIER_5 only is ignored (does not clamp CPU)");
    check(qos::decode_task_base_qos_bg(0x00FF0006u, 0x00FE0001u, &bg) && !bg,
          "TASK_BASE_QOS_POLICY throughput TIER_0 clears bg_clamp even with latency TIER_5");
    check(qos::decode_task_base_qos_bg(0x00FF0001u, 0x00FE0001u, &bg) && !bg,
          "TASK_BASE_QOS_POLICY TIER_0 -> clears bg_clamp");
    check(qos::decode_task_base_qos_bg(0x00FF0005u, 0x00FE0005u, &bg) && !bg,
          "TASK_BASE_QOS_POLICY TIER_4 -> clears bg_clamp");
    check(!qos::decode_task_base_qos_bg(0, 0, &bg), "TASK_BASE_QOS_POLICY UNSPECIFIED -> ignored");

    const uint32_t sup_lowpri[8] = {1, 1, 0, 0, 0, 0, 0, 0};
    const uint32_t sup_cpu[8] = {1, 0, 0, 0, 0, 0, 0, 1};
    const uint32_t sup_tp5[8] = {1, 0, 0, 0, 0, 0, 0x00FE0006u, 0};
    const uint32_t sup_timer_only[8] = {1, 0, 1, 0, 0, 0, 0, 0};
    const uint32_t sup_off[8] = {0, 1, 0, 0, 0, 0, 0, 1};
    check(qos::decode_task_suppression_bg(sup_lowpri, 8), "TASK_SUPPRESSION_POLICY lowpri_cpu -> bg_clamp");
    check(qos::decode_task_suppression_bg(sup_cpu, 8), "TASK_SUPPRESSION_POLICY suppressed_cpu -> bg_clamp");
    check(qos::decode_task_suppression_bg(sup_tp5, 8), "TASK_SUPPRESSION_POLICY throughput TIER_5 -> bg_clamp");
    check(!qos::decode_task_suppression_bg(sup_timer_only, 8),
          "TASK_SUPPRESSION_POLICY timer-only does not clamp CPU");
    check(!qos::decode_task_suppression_bg(sup_off, 8), "TASK_SUPPRESSION_POLICY active=0 clears bg_clamp");
  }

  // 9. sched_setaffinity invalid CPU mask returns EINVAL cleanly (no crash)
  {
    cpu_set_t bad;
    CPU_ZERO(&bad);
    CPU_SET(CPU_SETSIZE - 1, &bad);
    int r = sched_setaffinity(0, sizeof bad, &bad);
    check(r != 0 && errno == EINVAL, "sched_setaffinity with non-existent CPU fails with EINVAL");
  }

  printf("qostest: %s\n", failures == 0 ? "PASS" : "FAIL");
  return failures == 0 ? 0 : 1;
}
