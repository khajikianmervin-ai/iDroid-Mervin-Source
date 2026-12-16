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
inline constexpr int kPrioDarwinNonUi = 0x1001;

// Independent Darwin background-clamp sources tracked as a 6-bit mask in Proc::bg_clamp;
// a process is BG-clamped whenever any bit is set so sources never clobber one another.
inline constexpr uint8_t kBgSpawn = 1u << 0;        // posix_spawn DAEMON_BACKGROUND
inline constexpr uint8_t kBgProcessSelf = 1u << 1;  // PRIO_DARWIN_PROCESS (internal / self)
inline constexpr uint8_t kBgProcessExt = 1u << 2;   // PRIO_DARWIN_PROCESS (external PID)
inline constexpr uint8_t kBgRole = 1u << 3;         // PRIO_DARWIN_ROLE_DARWIN_BG
inline constexpr uint8_t kBgSuppression = 1u << 4;  // TASK_SUPPRESSION_POLICY
inline constexpr uint8_t kBgBaseQos = 1u << 5;      // TASK_BASE_QOS_POLICY
inline constexpr uint8_t kBgProcessAny = kBgSpawn | kBgProcessSelf | kBgProcessExt;

inline constexpr uint32_t kDefaultRtPriority = 97u;  // BASEPRI_RTQUEUES
inline constexpr uint32_t kMaxRtPriority = 127u;     // MAXPRI (NRQS_MAX - 1)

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

// Darwin libpthread flags for bsdthread_create, pthread_priority_t, and BSDTHREAD_CTL_SET_SELF.
inline constexpr uint32_t kPthreadStartQosClass = 0x08000000u;
inline constexpr uint32_t kPthreadPrioritySchedPriFlag = 0x20000000u;
inline constexpr uint32_t kPthreadPriorityCooperativeFlag = 0x08000000u;
inline constexpr uint32_t kPthreadPriorityEventManagerFlag = 0x02000000u;
inline constexpr uint32_t kPthreadPriorityOverrideQosFlag = 0x00800000u;
inline constexpr uint64_t kPthreadSetSelfQosFlag = 0x1ull;
inline constexpr uint64_t kPthreadSetSelfVoucherFlag = 0x2ull;
inline constexpr uint64_t kPthreadSetSelfFixedPriorityFlag = 0x4ull;
inline constexpr uint64_t kPthreadSetSelfTimeshareFlag = 0x8ull;
inline constexpr uint64_t kPthreadSetSelfQosOverrideFlag = 0x40ull;
inline constexpr uint64_t kQosOverrideResourceWildcard = ~uint64_t{0};

// Compact per-thread table tracking active BSDTHREAD_CTL_QOS_OVERRIDE_START/END
// explicit overrides by resource identifier and refcount.
struct ExplicitOverrideTable {
  static constexpr int kCapacity = 16;
  uint64_t resource[kCapacity] = {};
  uint8_t qos[kCapacity] = {};
  uint8_t count[kCapacity] = {};
  uint8_t overflow_qos = 0;
  uint16_t overflow_count = 0;

  void clear() {
    for (int i = 0; i < kCapacity; ++i) {
      resource[i] = 0;
      qos[i] = 0;
      count[i] = 0;
    }
    overflow_qos = 0;
    overflow_count = 0;
  }

  uint8_t max_qos() const {
    uint8_t m = overflow_qos;
    for (int i = 0; i < kCapacity; ++i) {
      if (count[i] > 0 && qos[i] > m) m = qos[i];
    }
    return m;
  }

  uint8_t add(uint64_t res, uint8_t q) {
    if (q < kQosMaintenance || q > kQosUserInteractive) return max_qos();
    int free_idx = -1;
    for (int i = 0; i < kCapacity; ++i) {
      if (count[i] > 0) {
        if (resource[i] == res) {
          if (count[i] < 255) ++count[i];
          if (q > qos[i]) qos[i] = q;
          return max_qos();
        }
      } else if (free_idx < 0) {
        free_idx = i;
      }
    }
    if (free_idx >= 0) {
      resource[free_idx] = res;
      qos[free_idx] = q;
      count[free_idx] = 1;
    } else {
      if (overflow_count < 65535u) ++overflow_count;
      if (q > overflow_qos) overflow_qos = q;
    }
    return max_qos();
  }

  uint8_t remove(uint64_t res) {
    if (res == kQosOverrideResourceWildcard) {
      for (int i = 0; i < kCapacity; ++i) {
        if (count[i] > 0) {
          --count[i];
          if (count[i] == 0) {
            resource[i] = 0;
            qos[i] = 0;
          }
        }
      }
      if (overflow_count > 0) {
        --overflow_count;
        if (overflow_count == 0) overflow_qos = 0;
      }
      return max_qos();
    }
    for (int i = 0; i < kCapacity; ++i) {
      if (count[i] > 0 && resource[i] == res) {
        --count[i];
        if (count[i] == 0) {
          resource[i] = 0;
          qos[i] = 0;
        }
        return max_qos();
      }
    }
    if (overflow_count > 0) {
      --overflow_count;
      if (overflow_count == 0) overflow_qos = 0;
    }
    return max_qos();
  }
};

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

// Extracts XNU requested thread QoS class (1..6, or 0 if unspecified) from bits 8..13
// of a Darwin pthread_priority_t.
inline uint8_t decode_pthread_priority_qos(uint64_t pp) {
  if (pp & (kPthreadPrioritySchedPriFlag | kPthreadPriorityEventManagerFlag))
    return kQosUnspecified;
  const uint32_t bits = static_cast<uint32_t>((pp >> 8) & 0x3fu);
  if (!bits) return kQosUnspecified;
  const uint32_t q = static_cast<uint32_t>(__builtin_ctz(bits)) + 1u;
  return q <= kQosUserInteractive ? static_cast<uint8_t>(q) : kQosUnspecified;
}

// Extracts XNU cooperative dispatch override QoS class (1..6, or 0 if absent) from
// bits 14..21 of a Darwin pthread_priority_t when _PTHREAD_PRIORITY_OVERRIDE_QOS_FLAG is set.
inline uint8_t decode_pthread_priority_override_qos(uint64_t pp) {
  if (pp & (kPthreadPrioritySchedPriFlag | kPthreadPriorityEventManagerFlag))
    return kQosUnspecified;
  if (!(pp & kPthreadPriorityOverrideQosFlag)) return kQosUnspecified;
  const uint32_t bits = static_cast<uint32_t>((pp >> 14) & 0xffu);
  if (!bits) return kQosUnspecified;
  const uint32_t q = static_cast<uint32_t>(__builtin_ctz(bits)) + 1u;
  return q <= kQosUserInteractive ? static_cast<uint8_t>(q) : kQosUnspecified;
}

// Encodes XNU thread QoS class (1..6) back into a Darwin pthread_priority_t (0 if unspecified).
inline uint32_t encode_pthread_priority_qos(uint8_t qos) {
  if (qos < kQosMaintenance || qos > kQosUserInteractive) return 0u;
  return (1u << (8u + qos - 1u)) | 0xffu;
}

// Encodes requested and cooperative override QoS classes into a Darwin pthread_priority_t.
inline uint32_t encode_pthread_priority_qos_and_override(uint8_t req_qos, uint8_t ovr_qos,
                                                         uint32_t flags = 0) {
  uint32_t pp = flags & 0xff000000u;
  if (req_qos >= kQosMaintenance && req_qos <= kQosUserInteractive)
    pp |= (1u << (8u + req_qos - 1u)) | 0xffu;
  if (ovr_qos >= kQosMaintenance && ovr_qos <= kQosUserInteractive)
    pp |= (1u << (14u + ovr_qos - 1u)) | kPthreadPriorityOverrideQosFlag;
  return pp;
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

inline bool valid_darwin_process_prio(int32_t prio) {
  return prio == 0 || prio == kPrioDarwinBg || prio == kPrioDarwinNonUi;
}

// Validates THREAD_TIME_CONSTRAINT_POLICY (2) and THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY (10)
// parameters before mutating thread scheduling state.
inline bool valid_rt_policy(uint32_t flavor, const uint32_t* info, uint32_t count) {
  if (!info) return false;
  if (flavor == 2 /*THREAD_TIME_CONSTRAINT_POLICY*/) {
    if (count < 4) return false;
  } else if (flavor == 10 /*THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY*/) {
    if (count < 5) return false;
    const uint32_t priority = info[4];
    if (priority < kDefaultRtPriority || priority > kMaxRtPriority) return false;
  } else {
    return false;
  }
  const uint32_t period = info[0];
  const uint32_t computation = info[1];
  const uint32_t constraint = info[2];
  if (computation == 0 || computation > constraint) return false;
  if (period > 0 && constraint > period) return false;
  return true;
}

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
// Returns true and sets *bg_out when both tiers are valid (THROUGHPUT_QOS_TIER_UNSPECIFIED
// clears kBgBaseQos; THROUGHPUT_QOS_TIER_5 enables it), false on invalid tags/indices.
inline bool decode_task_base_qos_bg(uint32_t latency_tier, uint32_t throughput_tier,
                                    bool* bg_out) {
  if (!bg_out) return false;
  if (latency_tier != 0) {
    const uint32_t lat_tag = latency_tier & 0xFFFF0000u;
    const uint32_t lat_idx = latency_tier & 0xFFFFu;
    if (lat_tag != kLatencyQosTag || lat_idx < 1 || lat_idx > 6) return false;
  }
  if (throughput_tier == 0) {
    *bg_out = false;
    return true;
  }
  const uint32_t tp_tag = throughput_tier & 0xFFFF0000u;
  const uint32_t tp_idx = throughput_tier & 0xFFFFu;
  if (tp_tag == kThroughputQosTag && tp_idx >= 1 && tp_idx <= 6) {
    *bg_out = (tp_idx == 6);
    return true;
  }
  return false;
}

// Decodes TASK_SUPPRESSION_POLICY {active, lowpri_cpu, timer_throttle, disk_throttle,
// cpu_limit, suspend, throughput_qos, suppressed_cpu, ...}: requires at least the 8
// core fields and engages BG clamp only when active and a CPU suppression field
// (lowpri_cpu, suppressed_cpu, or THROUGHPUT_QOS_TIER_5) is set.
inline bool decode_task_suppression_bg(const uint32_t* words, uint32_t count) {
  if (!words || count < 8 || words[0] == 0) return false;
  if (words[1] != 0 || words[7] != 0) return true;
  if ((words[6] & 0xFFFF0000u) == kThroughputQosTag && (words[6] & 0xFFFFu) == 6) return true;
  return false;
}

}  // namespace idroid::qos_policy
