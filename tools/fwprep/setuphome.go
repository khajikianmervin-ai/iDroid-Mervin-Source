// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
)

// Setup Assistant runs as a user of its own (_mbsetupuser), whose home mbsystemadministration
// makes on a RAM disk: an attached disk image, which needs a driver that is not here. Without
// the home there is no setup session, and loginwindow goes back to the Language Chooser, again
// and again. The home is a directory of the Data volume instead: the method
// (-[MBSAServer(MBSAServer_Utilities) _makeRAMDiskForUser:]) goes straight to making the
// directory that the disk is mounted on, skips the mount, and gives it to the user as before.

const setupAdministration = "System/Library/CoreServices/Setup Assistant.app/Contents/Resources/mbsystemadministration"

// A word of a program's first arm64e slice, by address, and what it becomes.
type wordPatch struct {
	addr     uint64
	from, to uint32
}

// macOS 27.3 (26C62).
var setupHomePatches = []wordPatch{
	{0x100010408, 0xD0000188, 0xAA1F03F4}, // no image to release: mov x20, xzr
	{0x10001040C, 0xF9406900, 0xAA1F03F5}, // nor a disk: mov x21, xzr
	{0x100010410, 0x9400531E, 0x14000002}, // over the attach, b 0x100010418 (x25 is used later)
	{0x10001041C, 0xF9419720, 0x14000062}, // and on to the directory, b 0x1000105a4
	{0x100010618, 0x36000E9A, 0x36000DFA}, // not made: tbz to the end that has no disk, 0x1000107d4
	{0x10001061C, 0xF9403BE8, 0x14000020}, // over the mount, b 0x10001069c
	{0x1000107C4, 0x1400000F, 0x14000018}, // done: the same end, b 0x100010824
}

// opendirectoryd gives the first user a SecureToken: a key of the Secure Enclave's that unlocks
// the disk. Here are neither, and it fails the password along with the token. Its module for
// local users finds no user eligible for one
// (_plistfile_attrs_is_eligible_for_sepCredential), as with a user whose record blocks it, and
// keeps the password's hash alone.

const localUsersModule = "System/Library/OpenDirectory/Modules/PlistFile.bundle/Contents/MacOS/PlistFile"

// macOS 27.3 (26C62).
var localUsersPatches = []wordPatch{
	{0x94DC, 0xD503237F, 0x52800000}, // mov w0, #0
	{0x94E0, 0xA9BC5FF8, 0xD65F03C0}, // ret
}

// firstArm64e is where the program's first arm64e slice starts, the one ikernel loads.
func firstArm64e(f *os.File) (int64, error) {
	var h [8]byte
	if _, err := f.ReadAt(h[:], 0); err != nil {
		return 0, err
	}
	be := binary.BigEndian
	if be.Uint32(h[:]) != 0xCAFEBABE {
		return 0, nil // the slice alone
	}
	for i := int64(0); i < int64(min(be.Uint32(h[4:]), 16)); i++ {
		var a [20]byte
		if _, err := f.ReadAt(a[:], 8+i*20); err != nil {
			return 0, err
		}
		if be.Uint32(a[:]) == 0x0100000C && be.Uint32(a[4:])&0xffffff == 2 {
			return int64(be.Uint32(a[8:])), nil
		}
	}
	return 0, fmt.Errorf("no arm64e slice")
}

// patchProgram makes all of the patches in the program at path, or none: each word has to be
// the one expected, or the patched one already.
func patchProgram(path string, patches []wordPatch) error {
	info, err := os.Stat(path)
	if err != nil {
		return err
	}
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	slice, err := firstArm64e(f)
	if err != nil {
		return fmt.Errorf("%s: %w", filepath.Base(path), err)
	}
	const textBase = 0x100000000 // __TEXT's address in a program (0 in a bundle): the slice's first byte
	todo := false
	for _, p := range patches {
		var b [4]byte
		if _, err := f.ReadAt(b[:], slice+int64(p.addr&^textBase)); err != nil {
			return err
		}
		switch le.Uint32(b[:]) {
		case p.from:
			todo = true
		case p.to:
		default:
			return fmt.Errorf("%s: unexpected code at %#x", filepath.Base(path), p.addr)
		}
	}
	if !todo {
		return nil
	}
	if err := os.Chmod(path, info.Mode().Perm()|0o200); err != nil {
		return err
	}
	defer os.Chmod(path, info.Mode().Perm())
	w, err := os.OpenFile(path, os.O_WRONLY, 0)
	if err != nil {
		return err
	}
	for _, p := range patches {
		if _, err := w.WriteAt(le.AppendUint32(nil, p.to), slice+int64(p.addr&^textBase)); err != nil {
			w.Close()
			return err
		}
	}
	return w.Close()
}

// prepareSetup makes the patches where the root is the version they are for.
func prepareSetup(root string) error {
	program := filepath.Join(root, setupAdministration)
	if _, err := os.Stat(program); os.IsNotExist(err) {
		return nil // no Setup Assistant
	}
	b, err := os.ReadFile(filepath.Join(root, "System/Library/CoreServices/SystemVersion.plist"))
	if err != nil {
		return err
	}
	if !bytes.Contains(b, []byte("<string>26C62</string>")) {
		return fmt.Errorf("Setup Assistant is known for macOS 27.3 (26C62) only")
	}
	if err := patchProgram(program, setupHomePatches); err != nil {
		return err
	}
	return patchProgram(filepath.Join(root, localUsersModule), localUsersPatches)
}
