// SPDX-License-Identifier: GPL-3.0-or-later

#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "abi.h"

static void peek(const char* key, mach_port_t port, mach_port_seqno_t seq, unsigned elements) {
  mach_msg_max_trailer_t trailer = {0};
  mach_msg_type_number_t count = sizeof trailer;
  mach_msg_size_t size = 0;
  mach_msg_id_t id = 0;
  kern_return_t kr = mach_port_peek(mach_task_self(), port, MACH_RCV_TRAILER_ELEMENTS(elements),
                                   &seq, &size, &id, (mach_msg_trailer_info_t)&trailer, &count);
  if (kr != KERN_SUCCESS) {
    REC(key, "kr=%d", kr);
    return;
  }
  REC(key, "kr=%d seq=%u size=%u id=%d count=%u type=%u trailer_size=%u seq_matches=%d uid_matches=%d pid_matches=%d",
      kr, seq, size, id, count, trailer.msgh_trailer_type, trailer.msgh_trailer_size,
      count >= sizeof(mach_msg_seqno_trailer_t) && trailer.msgh_seqno == seq,
      count >= sizeof(mach_msg_security_trailer_t) && trailer.msgh_sender.val[0] == geteuid(),
      count >= sizeof(mach_msg_audit_trailer_t) && trailer.msgh_audit.val[5] == (uint32_t)getpid());
}

static void send(mach_port_t port, mach_msg_id_t id, mach_msg_size_t size) {
  struct {
    mach_msg_header_t head;
    uint32_t word;
  } message = {0};
  message.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
  message.head.msgh_size = size;
  message.head.msgh_remote_port = port;
  message.head.msgh_id = id;
  if (mach_msg(&message.head, MACH_SEND_MSG, size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) != KERN_SUCCESS)
    _exit(1);
}

static void receive(const char* key, mach_port_t port) {
  struct {
    mach_msg_header_t head;
    uint32_t words[20];
  } message = {0};
  kern_return_t kr = mach_msg(&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof message,
                             port, 0, MACH_PORT_NULL);
  REC(key, "kr=%d id=%d size=%u", kr, message.head.msgh_id, message.head.msgh_size);
  if (kr == KERN_SUCCESS) mach_msg_destroy(&message.head);
}

int main(void) {
  mach_port_t self = mach_task_self(), port = MACH_PORT_NULL;
  if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS ||
      mach_port_insert_right(self, port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS)
    return 1;

  peek("empty", port, 0, MACH_RCV_TRAILER_NULL);
  send(port, 41, sizeof(mach_msg_header_t));
  send(port, 42, sizeof(mach_msg_header_t) + 4);
  peek("head", port, 0, MACH_RCV_TRAILER_NULL);
  peek("next", port, 1, MACH_RCV_TRAILER_AUDIT);
  peek("beyond queue", port, 2, MACH_RCV_TRAILER_NULL);
  peek("head again", port, 0, MACH_RCV_TRAILER_SEQNO);
  receive("receive first", port);
  peek("advanced head", port, 0, MACH_RCV_TRAILER_SENDER);
  receive("receive second", port);
  peek("drained", port, 0, MACH_RCV_TRAILER_NULL);

  struct {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t desc;
  } complex = {0};
  complex.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
  complex.head.msgh_size = sizeof complex;
  complex.head.msgh_remote_port = port;
  complex.head.msgh_id = 43;
  complex.body.msgh_descriptor_count = 1;
  complex.desc.name = port;
  complex.desc.disposition = MACH_MSG_TYPE_COPY_SEND;
  complex.desc.type = MACH_MSG_PORT_DESCRIPTOR;
  if (mach_msg(&complex.head, MACH_SEND_MSG, sizeof complex, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL)
      != KERN_SUCCESS)
    return 1;
  peek("port descriptor", port, 0, MACH_RCV_TRAILER_NULL);
  receive("receive port descriptor", port);

  mach_port_mod_refs(self, port, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_deallocate(self, port);
  ABI_END();
  return 0;
}
