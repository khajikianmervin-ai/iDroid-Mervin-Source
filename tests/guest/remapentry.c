// SPDX-License-Identifier: GPL-3.0-or-later

// Pages mapped at two addresses (vm_remap without copy), then given to others as a memory
// entry made from one of the two. launchservicesd publishes the list of running apps so: it
// writes at the first address and hands out the second. A write at any of the three has to be
// read at the others, whichever address the entry was made from.
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <stdint.h>
#include <stdio.h>

static int check(int from_first, vm_size_t part) {
  const vm_size_t size = 4 * vm_page_size;
  const vm_size_t at_off = part ? vm_page_size : 0, n = part ? part : size;
  vm_address_t a = 0, b = 0, c = 0;
  vm_prot_t cur = 0, max = 0;
  if (vm_allocate(mach_task_self(), &a, size, VM_FLAGS_ANYWHERE)) return 1;
  uint32_t* first = (uint32_t*)a;
  first[at_off / 4] = 100;
  if (vm_remap(mach_task_self(), &b, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(), a, FALSE, &cur,
               &max, VM_INHERIT_NONE))
    return 2;
  vm_protect(mach_task_self(), b, size, TRUE, VM_PROT_READ);
  vm_protect(mach_task_self(), b, size, FALSE, VM_PROT_READ);

  memory_object_size_t len = n;
  mach_port_t entry = MACH_PORT_NULL;
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &len, (from_first ? a : b) + at_off,
                                               VM_PROT_READ, &entry, MACH_PORT_NULL);
  if (kr) {
    printf("mach_make_memory_entry_64: %d\n", kr);
    return 3;
  }
  kr = vm_map(mach_task_self(), &c, n, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, VM_PROT_READ,
              VM_PROT_READ, VM_INHERIT_NONE);
  if (kr) {
    printf("vm_map: %d\n", kr);
    return 4;
  }
  const volatile uint32_t* twin = (const uint32_t*)b;
  const volatile uint32_t* reader = (const uint32_t*)c;
  int bad = 0;
  bad |= reader[0] != 100;
  first[at_off / 4] = 138;
  first[(at_off + n) / 4 - 1] = 21;
  bad |= (reader[0] != 138 || reader[n / 4 - 1] != 21) << 1;
  bad |= (twin[at_off / 4] != 138 || twin[(at_off + n) / 4 - 1] != 21) << 2;
  // What the entry does not cover is still the same pages at both addresses.
  first[size / 4 - 1] = 7;
  bad |= (twin[size / 4 - 1] != 7) << 3;
  if (bad) printf("entry from the %s address, %#lx bytes: %#x\n", from_first ? "first" : "second",
                  (unsigned long)n, bad);
  return bad;
}

int main(void) {
  int bad = 0;
  for (int from_first = 0; from_first < 2; ++from_first) {
    bad |= check(from_first, 0);
    bad |= check(from_first, vm_page_size);
  }
  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
