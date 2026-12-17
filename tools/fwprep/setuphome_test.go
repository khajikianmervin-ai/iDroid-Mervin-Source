// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"
)

func TestPatchProgram(t *testing.T) {
	const slice = 0x4000
	b := make([]byte, slice+0x100)
	be := binary.BigEndian
	be.PutUint32(b, 0xCAFEBABE)
	be.PutUint32(b[4:], 2)
	be.PutUint32(b[8:], 0x01000007) // another kind's, first
	be.PutUint32(b[28:], 0x0100000C)
	be.PutUint32(b[32:], 0x80000002)
	be.PutUint32(b[36:], slice)
	le.PutUint32(b[slice+0x10:], 0x11111111)
	le.PutUint32(b[slice+0x20:], 0x22222222)
	path := filepath.Join(t.TempDir(), "program")
	if err := os.WriteFile(path, b, 0o555); err != nil {
		t.Fatal(err)
	}
	// One of them does not fit: nothing is changed.
	if patchProgram(path, []wordPatch{{0x100000010, 0x11111111, 1}, {0x100000020, 3, 4}}) == nil {
		t.Error("patched a program it is not for")
	}
	if got, _ := os.ReadFile(path); !bytes.Equal(got, b) {
		t.Error("a refused program was changed")
	}
	want := bytes.Clone(b)
	le.PutUint32(want[slice+0x10:], 1)
	le.PutUint32(want[slice+0x20:], 2)
	for range 2 { // and once more, where it is done already
		if err := patchProgram(path, []wordPatch{{0x100000010, 0x11111111, 1}, {0x100000020, 0x22222222, 2}}); err != nil {
			t.Fatal(err)
		}
		if got, _ := os.ReadFile(path); !bytes.Equal(got, want) {
			t.Error("not the patched program")
		}
	}
	if info, _ := os.Stat(path); info.Mode().Perm() != 0o555 {
		t.Errorf("mode %v", info.Mode())
	}
}
