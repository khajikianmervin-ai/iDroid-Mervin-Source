// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"
)

// A root for Setup Assistant has no account and no mark that setup is done, after its
// preparation and after a later repair; the mark Setup Assistant leaves then stays.
func TestPrepareMacOSDataForSetupAssistant(t *testing.T) {
	root := t.TempDir()
	if err := os.MkdirAll(filepath.Join(root, "System/Library/xpc"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist"), map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
		t.Fatal(err)
	}
	if err := prepareMacOSData(root, false); err != nil {
		t.Fatal(err)
	}
	none := func(when string) {
		t.Helper()
		for _, p := range []string{"private/var/db/.AppleSetupDone", "Users/darwin", "private/var/db/dslocal/nodes/Default/users/darwin.plist"} {
			if _, err := os.Lstat(filepath.Join(root, p)); !os.IsNotExist(err) {
				t.Errorf("%s: %s exists (%v)", when, p, err)
			}
		}
	}
	none("prepared")
	if err := repairMacOSData(root); err != nil {
		t.Fatal(err)
	}
	none("repaired")
	done := filepath.Join(root, "private/var/db/.AppleSetupDone")
	if err := os.WriteFile(done, nil, 0o400); err != nil {
		t.Fatal(err)
	}
	if err := repairMacOSData(root); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(done); err != nil {
		t.Errorf("repair removed .AppleSetupDone: %v", err)
	}
}
