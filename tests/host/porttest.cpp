// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the IPC name space (kernel/ipc.cpp): what a name holds, and what
// mach_port_deallocate leaves of a port set and of its members.
//   scripts/test-host.sh
#include <pthread.h>

#include <cstdint>
#include <cstdio>

#include "../../kernel/commpage.h"
#include "../../kernel/gpu.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/ipc.h"
#include "../../kernel/memobj.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

// The rest of the kernel is not part of this unit: the host hooks ipc.cpp links against
// are stubbed here; the shared arena and its lock are the real ones (kernel/shm.cpp).
namespace idroid {

int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) {
  return 0;  // no watcher or timer thread: this test sends no messages
}
namespace vm {
int map_anon(uint64_t*, uint64_t, uint64_t, uint32_t, int) { return 1; }
int deallocate(uint64_t, uint64_t) { return 0; }
}  // namespace vm
namespace gpu {
void event_port_gone(uint64_t) {}
}  // namespace gpu
namespace mig {
bool parse(Request&) { return false; }
uint64_t serve(trap::Ctx&, Kobj, const Request&, uint8_t*, uint32_t, uint32_t*, uint64_t*) {
  return 0;
}
}  // namespace mig
namespace proc {
Cred& cred() {
  static Cred c;
  return c;
}
int32_t asid() { return 100000; }
}  // namespace proc
namespace trap {
int32_t audit_auid_of(int32_t) { return -1; }
}  // namespace trap
namespace memobj {
void port_gone(uint64_t) {}
void task_gone(int) {}
}  // namespace memobj
namespace fileport {
void collect() {}
void port_gone(uint64_t) {}
}
namespace iosurface {
void port_gone(uint32_t) {}
}  // namespace iosurface
namespace commpage {
uint64_t g_timebase_numer = 1, g_timebase_denom = 1;
uint64_t absolute_time() { return 0; }
}  // namespace commpage

}  // namespace idroid

using namespace idroid;

static int failures;

static void expect(const char* what, long got, long want) {
  if (got != want) {
    printf("FAIL %s: %ld, want %ld\n", what, got, want);
    ++failures;
  } else {
    printf("ok   %s: %ld\n", what, got);
  }
}

int main() {
  shm::init();
  ipc::init(1);
  uint32_t type = 0;

  // A port-set name is deallocatable: XNU's ipc_right_dealloc destroys the set for a
  // MACH_PORT_TYPE_PORT_SET entry, as mach_port_mod_refs(PORT_SET, -1) does here. Its
  // members stay, and leave only that set (a port may be in several).
  uint32_t a = ipc::port_allocate(3), b = ipc::port_allocate(3), p = ipc::port_allocate(1);
  expect("insert into a", ipc::port_insert_member(p, a), 0);
  expect("insert into b", ipc::port_insert_member(p, b), 0);
  expect("deallocate the set", ipc::port_deallocate(a), 0);
  expect("the set name is gone", ipc::port_type(a, &type), 15);
  expect("the member lives", ipc::port_type(p, &type), 0);
  expect("it is a receive right", type, ipc::TYPE_RECEIVE);
  expect("still in the other set", ipc::port_extract_member(p, b), 0);
  expect("not in it twice", ipc::port_extract_member(p, b), 12);
  expect("no insert into the dead set", ipc::port_insert_member(p, a), 15);
  expect("deallocate the other set", ipc::port_deallocate(b), 0);
  // A receive right alone is no send right: deallocate refuses it (XNU
  // ipc_right_dealloc's default case).
  expect("deallocate a receive-only name", ipc::port_deallocate(p), 17);
  expect("the port still lives", ipc::port_type(p, &type), 0);

  // An empty set deallocates too.
  uint32_t empty = ipc::port_allocate(3);
  expect("deallocate the empty set", ipc::port_deallocate(empty), 0);
  expect("its name is gone", ipc::port_type(empty, &type), 15);

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
