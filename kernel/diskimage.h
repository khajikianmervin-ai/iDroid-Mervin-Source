// SPDX-License-Identifier: GPL-3.0-or-later

// Disk images (.dmg) for macOS guests: attached by unpacking their volume on the host.
//
// macOS attaches an image through a kernel driver (IOHDIXController for hdiutil's
// diskimages-helper, AppleDiskImagesController for DiskImages2: DiskImageMounter, diskutil
// image) that makes a disk of it, which diskarbitrationd then mounts with the volume's file
// system. ikernel has neither the drivers nor block devices or HFS+/APFS file systems: an
// IOServiceGetMatchingService of either class finds nothing, and the attach fails
// (hdiutil: "unable to load disk image driver - 0xE00002C0 ... Device not configured",
// kIOReturnNoDevice; DiskImageMounter's alert: "Disk image operation failed with error
// code 153").
//
// What is done instead: fwprep (the app's libfwprep.so; tools/fwprep/hfs.go, "fwprep dmg")
// reads the image (UDIF of any compression, a sparse image or bundle, or raw; HFS+ or APFS;
// files compressed by the file system decompressed, extended attributes and resource forks
// kept as ikernel keeps xattrs) and unpacks its volume into the guest's /Volumes, after
// checking that it fits on the host. That folder becomes a volume of the mount table
// (bsd_fs.cpp: add_volume): read-only (every write, create, unlink, rename or setattr under it
// fails with EROFS: darwin::is_read_only_host_path), local, nosuid, nodev, its fsid its own,
// its size the image's, so statfs, getfsstat and getattrlist see a mounted volume. It is
// typed apfs, as the other volumes here: LaunchServices refuses the apps of one typed hfs.
// The process that asked then posts com.apple.system.kernel.mount (notifyutil, as root:
// root_exec), as KernelEventAgent would, and diskarbitrationd and Finder take the volume up.
// unmount(2) of it (Finder's eject, umount, hdiutil detach) takes it away again, files and
// all, unless a process still has one of its files open or mapped (EBUSY, as a busy volume;
// MNT_FORCE, hdiutil detach -force, detaches it anyway). A boot removes what an earlier one
// left attached (the volumes' list: attached-volumes beside the root).
//
// Who asks for it: hdiutil attach/detach (its exec is answered here: exec_hook) and
// DiskImageMounter (a double-click on an image in Finder, `open X.dmg`): its open of the
// image attaches it, and then it becomes a shell that announces the volume and opens it.
// hdiutil info lists the images attached. Encrypted images are refused with a message.
#pragma once
#include <cstddef>

namespace idroid::diskimage {

// These are called from traps, which run on the signal stack: their buffers stay in their own
// frames (diskimage.cpp defines them noinline), not in their callers'.

// Attaches the image at guest path `image`. `mount_point`: where (a guest path), or null for
// /Volumes/NAME. 0 and the mount point in `on` (an image attached already gives its
// volume's), or a Darwin errno and a message in `error`.
int attach(const char* image, const char* mount_point, bool browse, char* on, size_t on_cap, char* error,
           size_t error_cap);

// Detaches the volume mounted at guest path `on`: 0 or a Darwin errno (EBUSY while a process
// has one of its files open or mapped, unless forced).
int detach(const char* on, bool force);

// exec_image's hook: an exec of hdiutil to attach or detach an image is done here, and the
// exec replaced with one that prints what hdiutil would have (/bin/sh). path (path::kMax) and
// argv are replaced when true (argv with a calloc'd array of strdup'd strings).
bool exec_hook(char* path, char*** argv);

// do_open's hook, before the open of host path `host_path` (Linux open flags): when it is
// DiskImageMounter opening a disk image, the image is attached and the process becomes a
// shell that announces and opens the volume (does not return then).
void opening(const char* host_path, int linux_flags);

// Whether this exec is the one that announces a volume coming or going: notifyutil -p
// com.apple.system.kernel.mount or .unmount. Those names are root's to post (notifyd), as
// KernelEventAgent does on macOS; the exec runs as a setuid-root one does (dyld ignores
// DYLD_ variables then), and can do nothing else.
bool root_exec(const char* path, char* const* argv);

// At boot, before the first process: the volumes an earlier boot attached are removed.
void boot();

}  // namespace idroid::diskimage
