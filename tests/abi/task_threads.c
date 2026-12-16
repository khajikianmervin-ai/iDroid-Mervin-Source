// SPDX-License-Identifier: GPL-3.0-or-later

#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>

#include "abi.h"

static void* worker(void* arg) {
  pthread_mutex_t* gate = arg;
  pthread_mutex_lock(gate);
  pthread_mutex_unlock(gate);
  return NULL;
}

int main(void) {
  alarm(10);
  mach_port_t task = mach_task_self();
  mach_port_t self = mach_thread_self();
  pthread_t thread;
  pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&gate);
  int err = pthread_create(&thread, NULL, worker, &gate);
  REC("create peer", "%d", err);
  if (err) return 1;
  mach_port_t peer = pthread_mach_thread_np(thread);
  mach_port_urefs_t before = 0, during = 0, after = 0;
  mach_port_get_refs(task, self, MACH_PORT_RIGHT_SEND, &before);
  thread_act_array_t ports = NULL;
  mach_msg_type_number_t count = 0;
  kern_return_t kr = task_threads(task, &ports, &count);
  REC("enumerate self", "kr=%d multiple=%d", kr, count >= 2);
  if (kr) return 1;
  int found_self = 0, found_peer = 0;
  for (mach_msg_type_number_t i = 0; i < count; i++) {
    found_self += ports[i] == self;
    found_peer += ports[i] == peer;
  }
  REC("distinct thread names", "self=%d peer=%d", found_self, found_peer);
  mach_port_get_refs(task, self, MACH_PORT_RIGHT_SEND, &during);
  int released = 1;
  for (mach_msg_type_number_t i = 0; i < count; i++)
    released &= mach_port_deallocate(task, ports[i]) == KERN_SUCCESS;
  mach_port_get_refs(task, self, MACH_PORT_RIGHT_SEND, &after);
  REC("send rights", "acquired=%d released=%d restored=%d", during == before + 1, released, after == before);
  REC("deallocate array", "kr=%d", vm_deallocate(task, (vm_address_t)ports, count * sizeof(*ports)));
  pthread_mutex_unlock(&gate);
  REC("join peer", "err=%d", pthread_join(thread, NULL));
  pthread_mutex_destroy(&gate);
  mach_port_deallocate(task, self);
  alarm(0);
  ABI_END();
  return 0;
}
