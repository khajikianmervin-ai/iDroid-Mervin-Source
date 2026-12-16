// SPDX-License-Identifier: GPL-3.0-or-later

// Pure QoS/background/real-time scheduling policy and Darwin ABI decoders.
// Kept free of arch-specific ucontext/trap headers so host unit tests can exercise it directly.
#pragma once

#include <sys/resource.h>

#include <cstdint>

#include "cpu_topo.h"

namespace idroid::qos_policy {

// XNU THREAD_QOS_* classes (osfmk/mach/thread_policy.h).
inline constexpr uint8_t kQosUnspecified = 0;
inline constexpr uint8_t kQosMaintenance = 1;
inline constexpr uint8_t kQosBackground = 2;
inline constexpr uint8_t kQosUtility = 3;
inline constexpr uint8_t kQosDefault = 4;
inline constexpr uint8_t kQosUserInitiated = 5;
inline constexpr uint8_t kQosUserInteractive = 6;

// Linux nice deltas relative to the process's starting nice value.
inline constexpr int kNiceBackground = 6;
inline constexpr int kNiceUtility = 2;
inline constexpr int kNiceInteractive = -4;
inline constexpr int kNiceRealtime = -8;

// Only hard-pin BG threads to E-cores when the E-cluster has at least 3 cores, avoiding
// starvation on 2-E-core SoCs where background threads and system services share 2 cores.
inline constexpr int kMinECpusForPin = 3;

// Darwin <sys/resource.h> setpriority/getpriority constants.
inline constexpr int kPrioDarwinThread = 3;
inline constexpr int kPrioDarwinProcess = 4;
inline constexpr int kPrioDarwinRole = 6;
inline constexpr int kPrioDarwinBg = 0x1000;

// Independent Darwin background-clamp sources tracked as a 4-bit mask in Proc::bg_clamp;
// a process is BG-clamped whenever any bit is set so sources never clobber one another.
inline constexpr uint8_t kBgProcess = 1u << 0;      // PRIO_DARWIN_PROCESS / DAEMON_BACKGROUND
inline constexpr uint8_t kBgRole = 1u << 1;         // PRIO_DARWIN_ROLE_DARWIN_BG
inline constexpr uint8_t kBgSuppression = 1u << 2;  // TASK_SUPPRESSION_POLICY
inline constexpr uint8_t kBgBaseQos = 1u << 3;      // TASK_BASE_QOS_POLICY

inline constexpr uint32_t kDefaultRtPriority = 97u;  // BASEPRI_RTQUEUES

inline constexpr int32_t kDarwinRoleDefault = 0;
inline constexpr int32_t kDarwinRoleUiFocal = 1;
inline constexpr int32_t kDarwinRoleUi = 2;
inline constexpr int32_t kDarwinRoleNonUi = 3;
inline constexpr int32_t kDarwinRoleUiNonFocal = 4;
inline constexpr int32_t kDarwinRoleTalLaunch = 5;
inline constexpr int32_t kDarwinRoleDarwinBg = 6;
inline constexpr int32_t kDarwinRoleUserInit = 7;

// Darwin bsd/sys/spawn_internal.h process type bits in _posix_spawnattr.psa_apptype (+36).
inline constexpr int32_t kSpawnProcTypeMask = 0x00000F00;
inline constexpr int32_t kSpawnDaemonBackground = 0x00000500;
inline constexpr int32_t kSpawnDaemonAdaptive = 0x00000600;

// Darwin osfmk/mach/task_policy.h TASK_BASE_QOS_POLICY tier tags.
inline constexpr uint32_t kThroughputQosTag = 0x00FE0000u;
inline constexpr uint32_t kLatencyQosTag = 0x00FF0000u;

// Darwin libpthread flags for bsdthread_create and BSDTHREAD_CTL_SET_SELF.
inline constexpr uint32_t kPthreadStartQosClass = 0x08000000u;
inline constexpr uint64_t kPthreadSetSelfQosFlag = 0x1ull;
inline constexpr uint64_t kPthreadSetSelfVoucherFlag = 0x2ull;
inline constexpr uint64_t kPthreadSetSelfFixedPriorityFlag = 0x4ull;
inline constexpr uint64_t kPthreadSetSelfTimeshareFlag = 0x8ull;

struct ThreadSchedState {
  uint8_t base_qos = 0;      // 0 unspecified, 1 maint .. 6 user_interactive
  uint8_t override_qos = 0;  // 0 none, 1..6 active QoS override
  bool thread_bg = false;    // PRIO_DARWIN_THREAD / THREAD_BACKGROUND_POLICY
  bool rt_policy = false;    // THREAD_TIME_CONSTRAINT_POLICY
};

struct SchedDecision {
  int nice = 0;        // absolute target Linux nice value, clamped to [min(base_nice, min_nice), 19]
  int nice_delta = 0;  // unclamped delta relative to base_nice
  bool pin_e = false;  // true => pin to topo.e_mask; false => unpin to topo.all_mask
};

// Lowest nice value permitted by Linux RLIMIT_NICE (20 - rlim_cur, floor -20; 20 when rlim_cur == 0).
inline int min_nice_from_rlimit(rlim_t rlim_cur) {
  if (rlim_cur == RLIM_INFINITY || rlim_cur >= 40) return -20;
  return static_cast<int>(20L - static_cast<long>(rlim_cur));
}

inline bool can_pin_e(const cpu_topo::Info& topo) {
  return topo.heterogeneous && topo.e_cpus >= kMinECpusForPin;
}

inline SchedDecision eval_sched(const ThreadSchedState& st, bool proc_bg_clamp,
                                const cpu_topo::Info& topo, int base_nice, int min_nice) {
  int delta = 0;
  bool pin_e = false;

  if (st.rt_policy) {
    delta = kNiceRealtime;
    pin_e = false;
  } else if (st.override_qos >= kQosUtility) {
    // An active Utility+ override lifts BG/Maintenance, thread_bg, and proc_bg_clamp, and
    // never demotes a thread whose own non-BG base QoS is already higher.
    const uint8_t base_eff =
        (st.thread_bg || proc_bg_clamp) ? kQosBackground : (st.base_qos ? st.base_qos : kQosDefault);
    const uint8_t eff = st.override_qos > base_eff ? st.override_qos : base_eff;
    if (eff == kQosUtility) delta = kNiceUtility;
    else if (eff >= kQosUserInteractive) delta = kNiceInteractive;
    else delta = 0;
    pin_e = false;
  } else if ((st.base_qos >= kQosMaintenance && st.base_qos <= kQosBackground) ||
             st.thread_bg || proc_bg_clamp) {
    delta = kNiceBackground;
    pin_e = can_pin_e(topo);
  } else if (st.base_qos == kQosUtility) {
    delta = kNiceUtility;
    pin_e = false;
  } else if (st.base_qos >= kQosUserInteractive) {
    delta = kNiceInteractive;
    pin_e = false;
  }

  const int floor_nice = base_nice < min_nice ? base_nice : min_nice;
  int target = base_nice + delta;
  if (target < floor_nice) target = floor_nice;
  if (target > 19) target = 19;
  if (target < -20) target = -20;
  return {target, delta, pin_e};
}

// Extracts XNU thread QoS class (1..6, or 0 if unspecified) from a Darwin pthread_priority_t.
inline uint8_t decode_pthread_priority_qos(uint64_t pp) {
  const uint32_t bits = static_cast<uint32_t>((pp >> 8) & 0x3fffu);
  if (!bits) return kQosUnspecified;
  const uint32_t q = static_cast<uint32_t>(__builtin_ctz(bits)) + 1u;
  return q <= kQosUserInteractive ? static_cast<uint8_t>(q) : kQosUnspecified;
}

// Encodes XNU thread QoS class (1..6) back into a Darwin pthread_priority_t (0 if unspecified).
inline uint32_t encode_pthread_priority_qos(uint8_t qos) {
  if (qos < kQosMaintenance || qos > kQosUserInteractive) return 0u;
  return (1u << (8u + qos - 1u)) | 0xffu;
}

// Extracts initial QoS class from bsdthread_create flags; ignores POSIX policy/importance
// bits when PTHREAD_START_QOSCLASS (0x08000000) is not set.
inline uint8_t decode_bsdthread_create_qos(uint32_t flags) {
  if (!(flags & kPthreadStartQosClass)) return kQosUnspecified;
  return decode_pthread_priority_qos(flags & 0x00ffffffu);
}

// Only DAEMON_BACKGROUND (0x500) starts BG-clamped; DAEMON_ADAPTIVE (0x600) is left
// unclamped so foreground IPC-donated adaptive daemons are not starved at spawn.
inline bool decode_spawn_apptype_bg(int32_t psa_apptype) {
  return (psa_apptype & kSpawnProcTypeMask) == kSpawnDaemonBackground;
}

inline bool valid_darwin_role(int32_t role) {
  return role >= kDarwinRoleDefault && role <= kDarwinRoleUserInit;
}

inline bool valid_darwin_bg_prio(int32_t prio) { return prio == 0 || prio == kPrioDarwinBg; }

inline bool decode_darwin_role_bg(int32_t role) { return role == kDarwinRoleDarwinBg; }

inline uint8_t update_bg_mask(uint8_t mask, uint8_t bit, bool on) {
  return on ? static_cast<uint8_t>(mask | bit) : static_cast<uint8_t>(mask & ~bit);
}

// THREAD_BACKGROUND_POLICY uses THREAD_BACKGROUND_POLICY_DARWIN_BG (0x1000) / 0 in XNU.
inline bool decode_thread_bg_policy(uint32_t val) {
  return val == static_cast<uint32_t>(kPrioDarwinBg);
}

inline uint32_t encode_thread_bg_policy(bool bg) {
  return bg ? static_cast<uint32_t>(kPrioDarwinBg) : 0u;
}

// Decodes TASK_BASE_QOS_POLICY {latency_tier, throughput_tier}: keys CPU BG clamp off
// throughput_tier only (matching XNU, where latency_tier governs timer coalescing).
// Returns true and sets *bg_out when a valid throughput tier (0..5) is specified
// (THROUGHPUT_QOS_TIER_5 => BG clamp), false if throughput_tier is unspecified.
inline bool decode_task_base_qos_bg(uint32_t /*latency_tier*/, uint32_t throughput_tier,
                                    bool* bg_out) {
  const uint32_t tp_tag = throughput_tier & 0xFFFF0000u;
  const uint32_t tp_idx = throughput_tier & 0xFFFFu;
  if (tp_tag == kThroughputQosTag && tp_idx >= 1 && tp_idx <= 6) {
    *bg_out = (tp_idx == 6);
    return true;
  }
  return false;
}

// Decodes TASK_SUPPRESSION_POLICY {active, lowpri_cpu, timer_throttle, disk_throttle,
// cpu_limit, suspend, throughput_qos, suppressed_cpu, ...}: engages BG clamp only when
// active and a CPU suppression field (lowpri_cpu, suppressed_cpu, or THROUGHPUT_QOS_TIER_5)
// is set.
inline bool decode_task_suppression_bg(const uint32_t* words, uint32_t count) {
  if (!words || count == 0 || words[0] == 0) return false;
  if (count == 1) return true;
  if (words[1] != 0) return true;
  if (count >= 8 && words[7] != 0) return true;
  if (count >= 7 && (words[6] & 0xFFFF0000u) == kThroughputQosTag && (words[6] & 0xFFFFu) == 6)
    return true;
  return false;
}

}  // namespace idroid::qos_policy
