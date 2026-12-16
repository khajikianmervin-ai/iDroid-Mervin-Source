// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestQuarantineBrokenPosters(t *testing.T) {
	root := t.TempDir()
	store := filepath.Join(root, "private/var/mobile/Library/Application Support",
		"PRBPosterExtensionDataStore/61/Extensions")
	config := func(provider, uuid, role, id string) string {
		dir := filepath.Join(store, provider, "configurations", uuid)
		if err := os.MkdirAll(filepath.Join(dir, "versions/0"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, posterRoleFile), []byte(role), 0o644); err != nil {
			t.Fatal(err)
		}
		if id != "" {
			if err := os.WriteFile(filepath.Join(dir, posterDescIDFile), []byte(id), 0o644); err != nil {
				t.Fatal(err)
			}
		}
		return dir
	}
	broken := config(clockPosterID, "BROKEN", ambientPosterRole, "")
	kept := []string{
		config(clockPosterID, "GOOD", ambientPosterRole, "some.descriptor"),
		config(clockPosterID, "LOCKSCREEN", "PRPosterRoleLockScreen", ""),
		config("com.apple.other.Poster", "OTHER", ambientPosterRole, ""),
	}

	// Twice: a second run finds nothing left to do.
	for i := 0; i < 2; i++ {
		if err := quarantineBrokenPosters(root); err != nil {
			t.Fatal(err)
		}
	}

	if _, err := os.Stat(broken); !os.IsNotExist(err) {
		t.Errorf("broken configuration still in the store: %v", err)
	}
	if _, err := os.Stat(filepath.Join(root, brokenPostersDir, "BROKEN", posterRoleFile)); err != nil {
		t.Errorf("broken configuration not kept aside: %v", err)
	}
	for _, dir := range kept {
		if _, err := os.Stat(dir); err != nil {
			t.Errorf("%s was moved: %v", filepath.Base(dir), err)
		}
	}
}
