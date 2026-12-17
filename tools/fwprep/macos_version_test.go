// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

func writeMacVersion(t *testing.T, root, version, build string) {
	t.Helper()
	dir := filepath.Join(root, "System/Library/CoreServices")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writeXMLPlist(filepath.Join(dir, "SystemVersion.plist"), map[string]any{
		"ProductName": "macOS", "ProductVersion": version, "ProductBuildVersion": build,
	}); err != nil {
		t.Fatal(err)
	}
}

func TestMacVersionStamps(t *testing.T) {
	for _, c := range []struct {
		version, build string
		v, b           uint32
	}{
		{"27.2.1", "26B131", 453116160, 54595680},
		{"27.3", "26C62", 453181440, 54659008},
	} {
		v, b, err := macVersionStamps(c.version, c.build)
		if err != nil || v != c.v || b != c.b {
			t.Errorf("%s (%s) = %d, %d, %v; want %d, %d", c.version, c.build, v, b, err, c.v, c.b)
		}
	}
	for _, c := range [][2]string{{"27.x", "26C62"}, {"27.300", "26C62"}, {"27.3", ""}, {"27.3", "C62"}} {
		if _, _, err := macVersionStamps(c[0], c[1]); err == nil {
			t.Errorf("%q (%q) was taken", c[0], c[1])
		}
	}
}

// A new root is stamped as its own version, so that it starts without the setup of a new one,
// and only 27.2.1 has its older menu bar turned on.
func TestPrepareMacOSDataVersion(t *testing.T) {
	for _, c := range []struct {
		version, build string
		oldMenuBar     bool
	}{{"27.2.1", "26B131", true}, {"27.3", "26C62", false}} {
		root := t.TempDir()
		writeMacVersion(t, root, c.version, c.build)
		if err := os.MkdirAll(filepath.Join(root, "System/Library/xpc"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.MkdirAll(filepath.Join(root, "private/etc"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := writePlist(filepath.Join(root, "System/Library/xpc/launchd.plist"),
			map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
			t.Fatal(err)
		}
		if err := prepareMacOSData(root); err != nil {
			t.Fatalf("%s: %v", c.version, err)
		}
		prefs := filepath.Join(root, "Users/darwin/Library/Preferences")
		var lw, sa map[string]any
		for name, v := range map[string]*map[string]any{"com.apple.loginwindow.plist": &lw, "com.apple.SetupAssistant.plist": &sa} {
			b, err := os.ReadFile(filepath.Join(prefs, name))
			if err != nil {
				t.Fatal(err)
			}
			if _, err := plist.Unmarshal(b, v); err != nil {
				t.Fatal(err)
			}
		}
		if lw["SystemVersionStampAsString"] != c.version || lw["MiniBuddyLaunchedForBuild"] != c.build ||
			sa["LastSeenCloudProductVersion"] != c.version || sa["LastSeenBuddyBuildVersion"] != c.build {
			t.Errorf("%s: stamps %v, %v", c.version, lw, sa)
		}
		_, err := os.Stat(filepath.Join(root, "Library/Preferences/FeatureFlags/Domain/MenuBar.plist"))
		if (err == nil) != c.oldMenuBar {
			t.Errorf("%s: MenuBar.plist: %v, want it there: %v", c.version, err, c.oldMenuBar)
		}
	}
}
