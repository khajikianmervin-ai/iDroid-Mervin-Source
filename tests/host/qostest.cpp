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
    check(qos::decode_pthread_priority_qos(0x020002ffull) == 0, "EVENT_MANAGER ignores QoS bits");
    check(qos::decode_pthread_priority_qos(0x200002ffull) == 0, "SCHED_PRI ignores QoS bits");
    check(qos::decode_pthread_priority_qos(1ull << (8 + 6)) == 0, "out-of-range QoS bit -> 0");

    // Cooperative SET_SELF override QoS bits (14..21) require _PTHREAD_PRIORITY_OVERRIDE_QOS_FLAG.
    bool coop_ok = true;
    for (uint8_t req = 1; req <= 6; ++req) {
      for (uint8_t ovr = 1; ovr <= 6; ++ovr) {
        const uint32_t pp = qos::encode_pthread_priority_qos_and_override(
            req, ovr, qos::kPthreadPriorityCooperativeFlag);
        if (qos::decode_pthread_priority_qos(pp) != req) coop_ok = false;
        if (qos::decode_pthread_priority_override_qos(pp) != ovr) coop_ok = false;
      }
    }
    check(coop_ok, "cooperative pthread_priority_t req+override QoS 1..6 round-trip cleanly");
    const uint32_t no_ovr_flag =
        qos::encode_pthread_priority_qos(2) | (1u << (14u + 5u - 1u));
    check(qos::decode_pthread_priority_qos(no_ovr_flag) == 2 &&
              qos::decode_pthread_priority_override_qos(no_ovr_flag) == 0,
          "override bits without OVERRIDE_QOS_FLAG ignored");
    const uint32_t ovr_only =
        qos::encode_pthread_priority_qos_and_override(0, 6, qos::kPthreadPriorityCooperativeFlag);
    check(qos::decode_pthread_priority_qos(ovr_only) == 0 &&
              qos::decode_pthread_priority_override_qos(ovr_only) == 6,
          "override bits (14..21) never bleed into base QoS decode when bits 8..13 are 0");
    const uint32_t sched_ovr = qos::encode_pthread_priority_qos_and_override(
        2, 5, qos::kPthreadPrioritySchedPriFlag);
    check(qos::decode_pthread_priority_qos(sched_ovr) == 0 &&
              qos::decode_pthread_priority_override_qos(sched_ovr) == 0,
          "SCHED_PRI suppresses both req and override QoS decode");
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
              !qos::valid_darwin_bg_prio(qos::kPrioDarwinNonUi) && !qos::valid_darwin_bg_prio(0x2000),
          "valid_darwin_bg_prio (PRIO_DARWIN_THREAD) accepts only 0 or PRIO_DARWIN_BG (0x1000)");
    check(qos::valid_darwin_process_prio(0) &&
              qos::valid_darwin_process_prio(qos::kPrioDarwinBg) &&
              qos::valid_darwin_process_prio(qos::kPrioDarwinNonUi) &&
              !qos::valid_darwin_process_prio(1) && !qos::valid_darwin_process_prio(-1) &&
              !qos::valid_darwin_process_prio(0x1002) && !qos::valid_darwin_process_prio(0x2000),
          "valid_darwin_process_prio accepts 0, PRIO_DARWIN_BG (0x1000), and PRIO_DARWIN_NONUI (0x1001)");

    // THREAD_BACKGROUND_POLICY ABI uses 0x1000 (PRIO_DARWIN_BG) / 0, not boolean 1.
    check(qos::decode_thread_bg_policy(0x1000u) && !qos::decode_thread_bg_policy(0u) &&
              !qos::decode_thread_bg_policy(1u) && !qos::decode_thread_bg_policy(0x1001u),
          "decode_thread_bg_policy requires exact 0x1000");
    check(qos::encode_thread_bg_policy(true) == 0x1000u &&
              qos::encode_thread_bg_policy(false) == 0u,
          "encode_thread_bg_policy returns 0x1000 or 0");

    // 6-bit Proc::bg_clamp source mask: DAEMON_BACKGROUND, internal/external PRIO_DARWIN_PROCESS,
    // role, suppression, and base QoS are independent and never clobber one another.
    uint8_t mask = 0;
    mask = qos::update_bg_mask(mask, qos::kBgSpawn, true);
    check(mask != 0 && !qos::decode_process_bg_clamp(mask, true) &&
              !qos::decode_process_bg_clamp(mask, false),
          "DAEMON_BACKGROUND alone clamps scheduling but reads 0 for self/ext PRIO_DARWIN_PROCESS");
    mask = qos::update_bg_mask(mask, qos::kBgProcessExt, true);
    check(!qos::decode_process_bg_clamp(mask, true) && qos::decode_process_bg_clamp(mask, false),
          "external PRIO_DARWIN_PROCESS reads 0 for self and 1 for external");
    mask = qos::update_bg_mask(mask, qos::kBgProcessSelf, true);
    check(qos::decode_process_bg_clamp(mask, true) && qos::decode_process_bg_clamp(mask, false),
          "self PRIO_DARWIN_PROCESS reads 1 for self independently of external");
    mask = qos::update_bg_mask(mask, qos::kBgRole, true);
    mask = qos::update_bg_mask(mask, qos::kBgSuppression, true);
    mask = qos::update_bg_mask(mask, qos::kBgBaseQos, true);
    check(mask == 0x3fu, "all 6 bg_clamp source bits are distinct");
    mask = qos::update_bg_mask(mask, qos::kBgProcessSelf, false);
    check(!qos::decode_process_bg_clamp(mask, true) && (mask & qos::kBgSpawn) != 0 &&
              qos::decode_process_bg_clamp(mask, false),
          "clearing PRIO_DARWIN_PROCESS self preserves DAEMON_BACKGROUND and external PID BG");
    mask = qos::update_bg_mask(mask, qos::kBgProcessExt, false);
    check(!qos::decode_process_bg_clamp(mask, false) && (mask & qos::kBgSpawn) != 0,
          "clearing external PRIO_DARWIN_PROCESS preserves DAEMON_BACKGROUND");
    mask = qos::update_bg_mask(mask, qos::kBgSpawn, false);
    check((mask & (qos::kBgSpawn | qos::kBgProcessSelf | qos::kBgProcessExt)) == 0 &&
              (mask & qos::kBgRole) != 0,
          "clearing all process BG bits leaves kBgRole/suppression/base_qos active");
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
    // Unspecified throughput tier is a valid replacement that clears kBgBaseQos.
    bg = true;
    check(qos::decode_task_base_qos_bg(0x00FF0006u, 0, &bg) && !bg,
          "TASK_BASE_QOS_POLICY latency TIER_5 + throughput UNSPECIFIED clears kBgBaseQos");
    bg = true;
    check(qos::decode_task_base_qos_bg(0, 0, &bg) && !bg,
          "TASK_BASE_QOS_POLICY UNSPECIFIED resets prior TIER_5 bg_clamp");
    check(qos::decode_task_base_qos_bg(0x00FF0006u, 0x00FE0001u, &bg) && !bg,
          "TASK_BASE_QOS_POLICY throughput TIER_0 clears bg_clamp even with latency TIER_5");
    check(qos::decode_task_base_qos_bg(0x00FF0001u, 0x00FE0001u, &bg) && !bg,
          "TASK_BASE_QOS_POLICY TIER_0 -> clears bg_clamp");
    check(qos::decode_task_base_qos_bg(0x00FF0005u, 0x00FE0005u, &bg) && !bg,
          "TASK_BASE_QOS_POLICY TIER_4 -> clears bg_clamp");
    bg = true;
    check(!qos::decode_task_base_qos_bg(0, 0x00FE0007u, &bg) && bg,
          "TASK_BASE_QOS_POLICY rejects invalid throughput tier without mutating bg_out");
    check(!qos::decode_task_base_qos_bg(0x00FF0007u, 0, &bg) && bg,
          "TASK_BASE_QOS_POLICY rejects invalid latency tier without mutating bg_out");

    const uint32_t sup_lowpri[16] = {1, 1, 0, 0, 0, 0, 0, 0};
    const uint32_t sup_cpu[16] = {1, 0, 0, 0, 0, 0, 0, 1};
    const uint32_t sup_tp5[16] = {1, 0, 0, 0, 0, 0, 0x00FE0006u, 0};
    const uint32_t sup_timer_only[16] = {1, 0, 0x00FF0006u, 0, 0, 0, 0, 0};
    const uint32_t sup_off[16] = {0, 1, 0, 0, 0, 0, 0, 1};
    const uint32_t sup_bad_timer[16] = {1, 1, 1, 0, 0, 0, 0, 0};
    const uint32_t sup_bad_timer_inactive[16] = {0, 0, 0x00FF0007u, 0, 0, 0, 0, 0};
    const uint32_t sup_bad_tp[16] = {1, 1, 0, 0, 0, 0, 0x00FE0007u, 0};
    const uint32_t sup_bad_tp_inactive[16] = {0, 0, 0, 0, 0, 0, 1, 0};
    bg = true;
    check(!qos::decode_task_suppression_bg(sup_lowpri, 1, &bg) &&
              !qos::decode_task_suppression_bg(sup_lowpri, 8, &bg) &&
              !qos::decode_task_suppression_bg(sup_lowpri, 15, &bg) && bg,
          "TASK_SUPPRESSION_POLICY rejects truncated counts (<16) without mutating bg_out");
    bg = false;
    check(qos::decode_task_suppression_bg(sup_lowpri, 16, &bg) && bg,
          "TASK_SUPPRESSION_POLICY 16-word lowpri_cpu -> bg_clamp");
    bg = false;
    check(qos::decode_task_suppression_bg(sup_cpu, 16, &bg) && bg,
          "TASK_SUPPRESSION_POLICY 16-word suppressed_cpu -> bg_clamp");
    bg = false;
    check(qos::decode_task_suppression_bg(sup_tp5, 16, &bg) && bg,
          "TASK_SUPPRESSION_POLICY 16-word throughput TIER_5 -> bg_clamp");
    bg = true;
    check(qos::decode_task_suppression_bg(sup_timer_only, 16, &bg) && !bg,
          "TASK_SUPPRESSION_POLICY valid LATENCY_QOS_TIER_5 timer-only does not clamp CPU");
    bg = true;
    check(qos::decode_task_suppression_bg(sup_off, 16, &bg) && !bg,
          "TASK_SUPPRESSION_POLICY active=0 clears bg_clamp");
    bg = true;
    check(!qos::decode_task_suppression_bg(sup_bad_timer, 16, &bg) &&
              !qos::decode_task_suppression_bg(sup_bad_timer_inactive, 16, &bg) && bg,
          "TASK_SUPPRESSION_POLICY rejects invalid timer_throttle (active or inactive)");
    check(!qos::decode_task_suppression_bg(sup_bad_tp, 16, &bg) &&
              !qos::decode_task_suppression_bg(sup_bad_tp_inactive, 16, &bg) && bg,
          "TASK_SUPPRESSION_POLICY rejects invalid throughput_qos (active or inactive)");
  }

  // 9. ExplicitOverrideTable: per-resource tracking, overlapping end orders, refcounts, >16 exact tracking
  {
    qos::ExplicitOverrideTable tbl{};
    constexpr uint64_t kResA = 0x10001000ull;
    constexpr uint64_t kResB = 0x20002000ull;

    // End higher resource first: max drops immediately from Interactive (6) to Utility (3).
    check(tbl.add(kResA, qos::kQosUserInteractive) == qos::kQosUserInteractive, "add resA Interactive -> 6");
    check(tbl.add(kResB, qos::kQosUtility) == qos::kQosUserInteractive, "add resB Utility -> stays 6");
    check(tbl.remove(kResA) == qos::kQosUtility, "end resA first -> drops to resB Utility (3)");
    check(tbl.remove(kResB) == 0, "end resB -> drops to 0");

    // End lower resource first: max stays Interactive (6) until resA ends.
    check(tbl.add(kResA, qos::kQosUserInteractive) == qos::kQosUserInteractive, "re-add resA Interactive -> 6");
    check(tbl.add(kResB, qos::kQosUtility) == qos::kQosUserInteractive, "re-add resB Utility -> stays 6");
    check(tbl.remove(kResB) == qos::kQosUserInteractive, "end resB first -> stays resA Interactive (6)");
    check(tbl.remove(0x99999999ull) == qos::kQosUserInteractive, "unmatched END preserves active resA");
    check(tbl.remove(kResA) == 0, "end resA -> drops to 0");

    // Duplicate resource refcounting and resource ID 0.
    check(tbl.add(0, qos::kQosUtility) == qos::kQosUtility, "resource 0 add Utility -> 3");
    check(tbl.add(0, qos::kQosUserInitiated) == qos::kQosUserInitiated, "resource 0 nested upgrade -> 5");
    check(tbl.remove(0) == qos::kQosUserInitiated, "first END on resource 0 keeps refcount=1 at 5");
    check(tbl.remove(0) == 0, "second END on resource 0 clears override");

    // Wildcard resource END decrements active entries.
    tbl.add(kResA, qos::kQosUserInteractive);
    tbl.add(kResB, qos::kQosUtility);
    check(tbl.remove(qos::kQosOverrideResourceWildcard) == 0, "wildcard END decrements all active entries");

    // Inline capacity (4) avoids heap allocation until a 5th distinct resource is active,
    // and frees the spill array as soon as spilled entries drain.
    for (uint64_t i = 1; i <= static_cast<uint64_t>(qos::ExplicitOverrideTable::kInlineCapacity); ++i)
      tbl.add(i, qos::kQosUtility);
    check(tbl.extra == nullptr && tbl.max_qos() == qos::kQosUtility,
          "up to kInlineCapacity (4) distinct resources stay inline without allocating");
    check(tbl.add(5, qos::kQosUserInteractive) == qos::kQosUserInteractive && tbl.extra != nullptr,
          "5th distinct resource spills to heap array");
    check(tbl.remove(5) == qos::kQosUtility && tbl.extra == nullptr,
          "removing spilled entry frees heap array cleanly");
    for (uint64_t i = 1; i <= static_cast<uint64_t>(qos::ExplicitOverrideTable::kInlineCapacity); ++i)
      tbl.remove(i);
    check(tbl.max_qos() == 0 && tbl.extra == nullptr, "draining inline entries returns to 0");

    // >16 distinct resources preserve exact resource identity, ignore unmatched END, and
    // recompute the exact remaining maximum on every END.
    for (uint64_t i = 1; i <= 16; ++i) tbl.add(i, qos::kQosUtility);
    check(tbl.add(17, qos::kQosUserInteractive) == qos::kQosUserInteractive,
          "17th distinct resource tracked at Interactive (6)");
    check(tbl.add(18, qos::kQosDefault) == qos::kQosUserInteractive,
          "18th distinct resource keeps max Interactive (6)");
    // Re-adding a spilled resource after an inline slot frees must increment the existing entry.
    tbl.remove(1);
    check(tbl.add(17, qos::kQosUserInteractive) == qos::kQosUserInteractive,
          "nested add on spilled resource 17 increments existing entry");
    check(tbl.remove(17) == qos::kQosUserInteractive,
          "first END on nested spilled resource 17 leaves refcount=1");
    for (uint64_t i = 2; i <= 16; ++i) tbl.remove(i);
    check(tbl.max_qos() == qos::kQosUserInteractive, "spilled max persists after inline entries end");
    check(tbl.remove(0xDEADBEEFull) == qos::kQosUserInteractive,
          "unmatched END does not consume spilled entries");
    check(tbl.remove(17) == qos::kQosDefault,
          "ending spilled resource 17 drops immediately to resource 18 Default (4)");
    check(tbl.remove(18) == 0, "ending final spilled resource 18 drains cleanly to 0");

    // Wildcard END across both inline and spilled (>16) entries with nested refcounts.
    for (uint64_t i = 1; i <= 20; ++i) tbl.add(i, qos::kQosUtility);
    tbl.add(20, qos::kQosUserInteractive);
    check(tbl.remove(qos::kQosOverrideResourceWildcard) == qos::kQosUserInteractive,
          "wildcard END decrements inline + spilled entries, keeping nested resource 20");
    check(tbl.remove(qos::kQosOverrideResourceWildcard) == 0,
          "second wildcard END drains remaining nested spilled entry");

    // Inline-only fork reset clears active inline entries.
    tbl.add(kResA, qos::kQosUserInteractive);
    tbl.reset_after_fork();
    check(tbl.max_qos() == 0, "reset_after_fork clears inline entries");
  }

  // 10. THREAD_TIME_CONSTRAINT(_WITH_PRIORITY)_POLICY validation and normalization
  {
    check(qos::kMinRtQuantum == 1200u && qos::kMaxRtQuantum == 1200000u,
          "RT quantum bounds match 50 us (1200) .. 50 ms (1200000) at 24 MHz");

    qos::RtPolicyParams out{};
    const uint32_t rt_ok[4] = {240000, 120000, 240000, 1};
    const uint32_t rt_aperiodic[4] = {0, 120000, 240000, 1};
    const uint32_t rt_constr_gt_period[4] = {100000, 120000, 240000, 1};
    const uint32_t rt_min_ok[4] = {0, 1200, 1200, 1};
    const uint32_t rt_min_too_low[4] = {0, 1199, 240000, 1};
    const uint32_t rt_max_ok[4] = {0, 1200000, 1200000, 1};
    const uint32_t rt_max_too_high[4] = {0, 1200001, 2000000, 1};
    const uint32_t rt_zero_comp[4] = {240000, 0, 240000, 1};
    const uint32_t rt_comp_gt_constr[4] = {240000, 250000, 240000, 1};
    const uint32_t rt_norm_half[4] = {500000, 20000, 400000, 1};
    const uint32_t rt_norm_cap[4] = {5000000, 200000, 3000000, 0};

    check(qos::decode_rt_policy(2, rt_ok, 4, &out) && out.computation == 120000 &&
              out.constraint == 240000 && out.priority == 97,
          "valid RT flavor 2 accepted");
    check(qos::decode_rt_policy(2, rt_aperiodic, 4, &out) && out.period == 0,
          "aperiodic (period=0) RT flavor 2 accepted");
    check(qos::decode_rt_policy(2, rt_constr_gt_period, 4, &out) && out.period == 100000 &&
              out.constraint == 240000,
          "RT constraint > period accepted (matches XNU)");
    check(qos::decode_rt_policy(2, rt_min_ok, 4, &out) && out.computation == 1200,
          "RT computation == 50 us (1200 ticks) accepted");
    check(qos::decode_rt_policy(2, rt_max_ok, 4, &out) && out.computation == 1200000,
          "RT computation == 50 ms (1200000 ticks) accepted");
    check(qos::decode_rt_policy(2, rt_norm_half, 4, &out) && out.computation == 200000 &&
              out.constraint == 400000,
          "RT computation < constraint/2 normalized up to constraint/2");
    check(qos::decode_rt_policy(2, rt_norm_cap, 4, &out) && out.computation == 1200000 &&
              out.constraint == 3000000 && out.preemptible == 0,
          "RT computation normalized from huge constraint clamps at 50 ms");

    const qos::RtPolicyParams saved = out;
    check(!qos::decode_rt_policy(2, rt_ok, 3, &out), "RT flavor 2 short count rejected");
    check(!qos::decode_rt_policy(2, rt_zero_comp, 4, &out), "RT computation == 0 rejected");
    check(!qos::decode_rt_policy(2, rt_min_too_low, 4, &out), "RT computation < 50 us rejected");
    check(!qos::decode_rt_policy(2, rt_max_too_high, 4, &out), "RT computation > 50 ms rejected");
    check(!qos::decode_rt_policy(2, rt_comp_gt_constr, 4, &out), "RT computation > constraint rejected");
    check(out.computation == saved.computation && out.constraint == saved.constraint,
          "rejected RT policies leave output untouched");

    const uint32_t rtp_min[5] = {240000, 120000, 240000, 1, 97};
    const uint32_t rtp_max[5] = {240000, 120000, 240000, 1, 127};
    const uint32_t rtp_norm[5] = {0, 10000, 300000, 1, 110};
    const uint32_t rtp_low[5] = {240000, 120000, 240000, 1, 96};
    const uint32_t rtp_high[5] = {240000, 120000, 240000, 1, 128};
    check(qos::decode_rt_policy(10, rtp_min, 5, &out) && out.priority == 97,
          "RT flavor 10 priority BASEPRI_RTQUEUES (97) accepted");
    check(qos::decode_rt_policy(10, rtp_max, 5, &out) && out.priority == 127,
          "RT flavor 10 priority MAXPRI (127) accepted");
    check(qos::decode_rt_policy(10, rtp_norm, 5, &out) && out.computation == 150000 &&
              out.priority == 110,
          "RT flavor 10 normalizes computation below constraint/2");
    check(!qos::decode_rt_policy(10, rtp_min, 4, &out), "RT flavor 10 short count rejected");
    check(!qos::decode_rt_policy(10, rtp_low, 5, &out), "RT flavor 10 priority < 97 rejected");
    check(!qos::decode_rt_policy(10, rtp_high, 5, &out), "RT flavor 10 priority > 127 rejected");
  }

  // 11. sched_setaffinity invalid CPU mask returns EINVAL cleanly (no crash)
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
