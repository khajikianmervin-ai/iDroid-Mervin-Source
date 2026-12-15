// SPDX-License-Identifier: GPL-3.0-or-later

// TASK_DYLD_INFO has a legacy reply without the format word. Record the
// returned lengths and format, keeping addresses and image sizes out of the log.
#include "abi.h"
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>

int main(void) {
  mach_port_t self = mach_task_self();
  for (mach_msg_type_number_t cap = 3; cap <= 6; ++cap) {
    integer_t words[6] = {0};
    mach_msg_type_number_t count = cap;
    kern_return_t kr = task_info(self, TASK_DYLD_INFO, words, &count);
    char key[32];
    snprintf(key, sizeof key, "capacity %u", cap);
    if (kr != KERN_SUCCESS) REC(key, "kr=%d", kr);
    else if (count < TASK_DYLD_INFO_COUNT) REC(key, "kr=%d count=%u", kr, count);
    else REC(key, "kr=%d count=%u format=%d", kr, count, words[4]);
  }

  // Image enumerators follow this pointer to parse dyld's own load commands.
  task_dyld_info_data_t dyld = {0};
  mach_msg_type_number_t n = TASK_DYLD_INFO_COUNT;
  kern_return_t result = task_info(self, TASK_DYLD_INFO, (task_info_t)&dyld, &n);
  const struct dyld_all_image_infos* images = (const void*)dyld.all_image_info_addr;
  const struct mach_header* header = result == KERN_SUCCESS && images ? images->dyldImageLoadAddress : NULL;
  REC("dyld image", "magic=%x filetype=%u", header ? header->magic : 0, header ? header->filetype : 0);

  mach_port_t name = MACH_PORT_NULL;
  kern_return_t kr = task_name_for_pid(self, getpid(), &name);
  REC("task_name_for_pid", "kr=%d", kr);
  if (kr == KERN_SUCCESS) {
    task_dyld_info_data_t info = {0};
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    kr = task_info(name, TASK_DYLD_INFO, (task_info_t)&info, &count);
    REC("name port", "kr=%d", kr);
    mach_port_deallocate(self, name);
  }
  ABI_END();
  return 0;
}
