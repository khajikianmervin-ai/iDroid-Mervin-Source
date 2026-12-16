// SPDX-License-Identifier: GPL-3.0-or-later

// posix_spawn's file actions on this process's descriptor table, and which descriptors
// they name for inheritance under POSIX_SPAWN_CLOEXEC_DEFAULT. XNU's
// exec_handle_file_actions (bsd/kern/kern_exec.c) applies them and marks the ones a
// later fdt_exec keeps; both are here so a host test can check the result on real
// descriptors.
#pragma once

namespace idroid::spawn {

// Applies the actions in XNU's _posix_spawn_file_actions (bsd/sys/spawn_internal.h):
// open, close, dup2, inherit (clear close-on-exec) and chdir, in order. With
// cloexec_default, every descriptor the actions did not name as a result is then
// closed, as XNU's fdt_exec closes at exec what was not marked for inheritance.
// setexec is POSIX_SPAWN_SETEXEC (this process becomes the image: its kevent state is kept).
// log_fd is the kernel's own log descriptor, which the guest cannot close (-1 if none).
void apply_file_actions(const void* actions, bool cloexec_default, int log_fd, bool setexec = false);

}  // namespace idroid::spawn
