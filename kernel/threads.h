// SPDX-License-Identifier: GPL-3.0-or-later

// Guest threads: pthreads (bsdthread_create/terminate) and the workqueue
// (workq_kernreturn), each a host thread running guest code natively.
#pragma once
#include <cstdint>
#include <ucontext.h>

#include "trap.h"

namespace idroid {
struct ThreadPolicy;
}

namespace idroid::threads {

struct GuestRegs {
  uint64_t x[8];
  uint64_t sp, pc, x18;
};

// Values from bsdthread_register.
struct Registration {
  uint64_t thread_start, wqthread, pthread_size;
  uint64_t dispatchqueue_offset;
  uint32_t tsd_offset;
  uint32_t mach_thread_self_offset;  // the kernel stores the thread port in this TSD slot
};
extern Registration g_reg;

// Publishes a guest thread's port before returning, or returns a host pthread error.
// `suspended`: the thread waits for thread_resume before it runs guest code (PTHREAD_START_SUSPENDED).
int spawn(const GuestRegs& r, uint32_t thread_port, bool suspended = false, uint8_t initial_qos = 0,
          int32_t initial_relpri = 0);

trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a);
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a);
trap::Sys bsdthread_ctl(const uint64_t* a);
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a);

// In a new process (fork): rebuild locks and forget the parent's workqueue.
void reset_after_fork();
// On execve: forget the old image's workqueue under lock.
void reset_on_exec();
// exec: other guest threads of the process end.
void kill_others();

// iOS's quality of service as the host's niceness (--no-qos-nice: off): a workqueue thread
// serving background or maintenance work runs at nice +6, utility at +2, the rest at the
// process's own; and a thread or process in PRIO_DARWIN_BG goes to +6 until cleared.
// Applied nice deltas stay strictly in [0, +6] (no negative boosts, no affinity pinning).
extern bool g_qos_nice;
void qos_nice_init();
void qos_nice_apply(uint32_t qos, int32_t relpri = 0);
// Set PRIO_DARWIN_THREAD internal background bit; returns 0, -2 (QoS removed), or EPERM.
int qos_nice_set_thread_bg(bool background);
bool qos_nice_is_background();
// Apply XNU QoS stripping / static-param validation for thread-scoped IOPOL_TYPE_DISK SET;
// returns 0, -2 (QoS removed), or EINVAL.
int qos_nice_on_thread_disk_iopol(int32_t policy);
// Ensure the main thread has a requested QoS on bsdthread_register and return its tier.
uint8_t qos_nice_register_main();
void qos_nice_refresh();
void qos_nice_refresh_process();
void qos_nice_refresh_process_from_signal();
void qos_nice_on_exec();
void qos_nice_on_exit();
void qos_nice_worker_reset(uint32_t qos = 0, bool manager = false);

uint8_t decode_pthread_priority_qos(uint64_t pp);
int32_t decode_pthread_priority_relpri(uint64_t pp);
uint32_t encode_pthread_priority_qos(uint8_t qos, int32_t relpri = 0);
uint32_t workq_upcall_flags(uint64_t pp);
int effective_nice_delta(const ThreadPolicy& p, bool proc_bg_clamp);

// Mach MIG thread_policy_set / thread_policy_get (kernel/mig.cpp).
// Returns KERN_SUCCESS (0), KERN_PROTECTION_FAILURE (2), KERN_INVALID_ARGUMENT (4),
// KERN_NOT_SUPPORTED (46), or KERN_POLICY_STATIC (51) (XNU osfmk/mach/kern_return.h).
int thread_policy_set(uint32_t thread_port, uint64_t thread_key, bool known_kthread, uint32_t flavor,
                      const uint32_t* info, uint32_t count);
int thread_policy_get(uint32_t thread_port, uint64_t thread_key, bool known_kthread, uint32_t flavor,
                      uint32_t* info, uint32_t* count, uint32_t* is_default);

// The workqueue kqueue has deliverable events: make sure a worker will collect them.
void kevent_request(bool manager);
// A workloop has events or a thread request: make sure a thread will serve it.
void workloop_request(uint64_t id, int32_t qos);

}  // namespace idroid::threads
