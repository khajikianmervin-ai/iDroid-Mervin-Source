// SPDX-License-Identifier: GPL-3.0-or-later

// Pure QoS/background/real-time scheduling policy and Darwin ABI decoders.
// Kept free of arch-specific ucontext/trap headers so host unit tests can exercise it directly.
#pragma once

#include <sys/resource.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "commpage.h"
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

inline constexpr uint32_t kDefaultRtPriority = 97u;  // BASEPRI_RTQUEUES
inline constexpr uint32_t kMaxRtPriority = 127u;     // MAXPRI (NRQS_MAX - 1)
// XNU real-time computation bounds in guest Mach absolute time ticks (50 us .. 50 ms).
inline constexpr uint32_t kMinRtQuantum =
    static_cast<uint32_t>((commpage::kFrequency * 50ull) / 1000000ull);
inline constexpr uint32_t kMaxRtQuantum =
    static_cast<uint32_t>((commpage::kFrequency * 50ull) / 1000ull);
// struct task_suppression_policy has 16 integer_t fields (osfmk/mach/task_policy_private.h).
inline constexpr uint32_t kTaskSuppressionPolicyCount = 16u;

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

// Per-thread table tracking active BSDTHREAD_CTL_QOS_OVERRIDE_START/END explicit overrides
// by resource identifier and refcount. Keeps the first 16 distinct resources inline and
// spills additional distinct resources to a heap array so resource identity is never lost.
struct ExplicitOverrideTable {
  struct Entry {
    uint64_t resource = 0;
    uint8_t qos = 0;
    uint16_t count = 0;
  };
  static constexpr int kInlineCapacity = 16;
  Entry inline_entries[kInlineCapacity] = {};
  Entry* extra = nullptr;
  size_t extra_len = 0;
  size_t extra_cap = 0;

  ExplicitOverrideTable() = default;
  ~ExplicitOverrideTable() { std::free(extra); }
  ExplicitOverrideTable(const ExplicitOverrideTable&) = delete;
  ExplicitOverrideTable& operator=(const ExplicitOverrideTable&) = delete;

  void clear() {
    for (int i = 0; i < kInlineCapacity; ++i) inline_entries[i] = {};
    std::free(extra);
    extra = nullptr;
    extra_len = 0;
    extra_cap = 0;
  }

  // Fork-child reset: drops any inherited heap pointer without calling free() in case
  // another parent thread held the allocator lock during fork().
  void reset_after_fork() {
    for (int i = 0; i < kInlineCapacity; ++i) inline_entries[i] = {};
    extra = nullptr;
    extra_len = 0;
    extra_cap = 0;
  }

  uint8_t max_qos() const {
    uint8_t m = 0;
    for (int i = 0; i < kInlineCapacity; ++i) {
      if (inline_entries[i].count > 0 && inline_entries[i].qos > m) m = inline_entries[i].qos;
    }
    for (size_t i = 0; i < extra_len; ++i) {
      if (extra[i].count > 0 && extra[i].qos > m) m = extra[i].qos;
    }
    return m;
  }

  uint8_t add(uint64_t res, uint8_t q) {
    if (q < kQosMaintenance || q > kQosUserInteractive) return max_qos();
    int free_idx = -1;
    for (int i = 0; i < kInlineCapacity; ++i) {
      if (inline_entries[i].count > 0) {
        if (inline_entries[i].resource == res) {
          if (inline_entries[i].count < UINT16_MAX) ++inline_entries[i].count;
          if (q > inline_entries[i].qos) inline_entries[i].qos = q;
          return max_qos();
        }
      } else if (free_idx < 0) {
        free_idx = i;
      }
    }
    for (size_t i = 0; i < extra_len; ++i) {
      if (extra[i].resource == res) {
        if (extra[i].count < UINT16_MAX) ++extra[i].count;
        if (q > extra[i].qos) extra[i].qos = q;
        return max_qos();
      }
    }
    if (free_idx >= 0) {
      inline_entries[free_idx] = {res, q, 1};
      return max_qos();
    }
    if (extra_len == extra_cap) {
      const size_t next_cap = extra_cap ? extra_cap * 2 : 16;
      if (next_cap < extra_cap || next_cap > SIZE_MAX / sizeof(Entry)) return max_qos();
      auto* next = static_cast<Entry*>(std::realloc(extra, next_cap * sizeof(Entry)));
      if (!next) return max_qos();
      extra = next;
      extra_cap = next_cap;
    }
    extra[extra_len++] = {res, q, 1};
    return max_qos();
  }

  uint8_t remove(uint64_t res) {
    if (res == kQosOverrideResourceWildcard) {
      for (int i = 0; i < kInlineCapacity; ++i) {
        if (inline_entries[i].count > 0 && --inline_entries[i].count == 0) inline_entries[i] = {};
      }
      size_t dst = 0;
      for (size_t i = 0; i < extra_len; ++i) {
        if (extra[i].count > 0 && --extra[i].count > 0) {
          if (dst != i) extra[dst] = extra[i];
          ++dst;
        }
      }
      extra_len = dst;
      if (extra_len == 0 && extra) {
        std::free(extra);
        extra = nullptr;
        extra_cap = 0;
      }
      return max_qos();
    }
    for (int i = 0; i < kInlineCapacity; ++i) {
      if (inline_entries[i].count > 0 && inline_entries[i].resource == res) {
        if (--inline_entries[i].count == 0) inline_entries[i] = {};
        return max_qos();
      }
    }
    for (size_t i = 0; i < extra_len; ++i) {
      if (extra[i].resource == res) {
        if (--extra[i].count == 0) {
          extra[i] = extra[--extra_len];
          if (extra_len == 0) {
            std::free(extra);
            extra = nullptr;
            extra_cap = 0;
          }
        }
        return max_qos();
      }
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

struct RtPolicyParams {
  uint32_t period = 0;
  uint32_t computation = 120000;
  uint32_t constraint = 240000;
  uint32_t preemptible = 1;
  uint32_t priority = kDefaultRtPriority;
};

// Validates and normalizes THREAD_TIME_CONSTRAINT_POLICY (2) and
// THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY (10) per XNU thread_policy.c:
// enforces computation in [50 us, 50 ms] and computation <= constraint with no period
// restriction, and raises computation below constraint/2 up to min(constraint/2, 50 ms).
inline bool decode_rt_policy(uint32_t flavor, const uint32_t* info, uint32_t count,
                             RtPolicyParams* out) {
  if (!info || !out) return false;
  uint32_t priority = kDefaultRtPriority;
  if (flavor == 2 /*THREAD_TIME_CONSTRAINT_POLICY*/) {
    if (count < 4) return false;
  } else if (flavor == 10 /*THREAD_TIME_CONSTRAINT_WITH_PRIORITY_POLICY*/) {
    if (count < 5) return false;
    priority = info[4];
    if (priority < kDefaultRtPriority || priority > kMaxRtPriority) return false;
  } else {
    return false;
  }
  const uint32_t period = info[0];
  uint32_t computation = info[1];
  const uint32_t constraint = info[2];
  if (constraint < computation || computation < kMinRtQuantum || computation > kMaxRtQuantum)
    return false;
  if (computation < constraint / 2) {
    computation = constraint / 2;
    if (computation > kMaxRtQuantum) computation = kMaxRtQuantum;
  }
  out->period = period;
  out->computation = computation;
  out->constraint = constraint;
  out->preemptible = info[3];
  out->priority = priority;
  return true;
}

inline bool decode_darwin_role_bg(int32_t role) { return role == kDarwinRoleDarwinBg; }

inline uint8_t update_bg_mask(uint8_t mask, uint8_t bit, bool on) {
  return on ? static_cast<uint8_t>(mask | bit) : static_cast<uint8_t>(mask & ~bit);
}

// getpriority(PRIO_DARWIN_PROCESS) reports only the matching internal (self) or external
// request bit, matching XNU TASK_POLICY_INTERNAL / TASK_POLICY_EXTERNAL separation.
inline bool decode_process_bg_clamp(uint8_t mask, bool is_self) {
  return (mask & (is_self ? kBgProcessSelf : kBgProcessExt)) != 0;
}

// THREAD_BACKGROUND_POLICY uses THREAD_BACKGROUND_POLICY_DARWIN_BG (0x1000) / 0 in XNU.
inline bool decode_thread_bg_policy(uint32_t val) {
  return val == static_cast<uint32_t>(kPrioDarwinBg);
}

inline uint32_t encode_thread_bg_policy(bool bg) {
  return bg ? static_cast<uint32_t>(kPrioDarwinBg) : 0u;
}

inline bool valid_latency_qos_tier(uint32_t tier) {
  if (tier == 0) return true;
  const uint32_t tag = tier & 0xFFFF0000u;
  const uint32_t idx = tier & 0xFFFFu;
  return tag == kLatencyQosTag && idx >= 1 && idx <= 6;
}

inline bool valid_throughput_qos_tier(uint32_t tier) {
  if (tier == 0) return true;
  const uint32_t tag = tier & 0xFFFF0000u;
  const uint32_t idx = tier & 0xFFFFu;
  return tag == kThroughputQosTag && idx >= 1 && idx <= 6;
}

// Decodes TASK_BASE_QOS_POLICY {latency_tier, throughput_tier}: keys CPU BG clamp off
// throughput_tier only (matching XNU, where latency_tier governs timer coalescing).
// Returns true and sets *bg_out when both tiers are valid (THROUGHPUT_QOS_TIER_UNSPECIFIED
// clears kBgBaseQos; THROUGHPUT_QOS_TIER_5 enables it), false on invalid tags/indices.
inline bool decode_task_base_qos_bg(uint32_t latency_tier, uint32_t throughput_tier,
                                    bool* bg_out) {
  if (!bg_out) return false;
  if (!valid_latency_qos_tier(latency_tier) || !valid_throughput_qos_tier(throughput_tier))
    return false;
  *bg_out = (throughput_tier == (kThroughputQosTag | 6u));
  return true;
}

// Validates and decodes TASK_SUPPRESSION_POLICY (16 integer_t words: active, lowpri_cpu,
// timer_throttle, disk_throttle, cpu_limit, suspend, throughput_qos, suppressed_cpu,
// background_sockets, reserved[7]). Requires all 16 words and valid latency/throughput
// QoS tiers; sets *bg_out when active and a CPU suppression field is set.
inline bool decode_task_suppression_bg(const uint32_t* words, uint32_t count, bool* bg_out) {
  if (!words || !bg_out || count < kTaskSuppressionPolicyCount) return false;
  if (!valid_latency_qos_tier(words[2]) || !valid_throughput_qos_tier(words[6])) return false;
  if (words[0] == 0) {
    *bg_out = false;
    return true;
  }
  *bg_out = (words[1] != 0 || words[7] != 0 || words[6] == (kThroughputQosTag | 6u));
  return true;
}

}  // namespace idroid::qos_policy
