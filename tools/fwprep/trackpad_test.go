// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"
)

const trackpadPersonalities = `<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict><key>IOKitPersonalities</key><dict>
<key>Bluetooth</key><dict><key>VendorID</key><integer>76</integer>
	<key>ProductIDArray</key><array><integer>613</integer></array>
	<key>DefaultMultitouchProperties</key><dict><key>parser-type</key><integer>1</integer></dict></dict>
<key>Actuator</key><dict><key>VendorID</key><integer>1452</integer>
	<key>ProductIDArray</key><array><integer>613</integer></array></dict>
<key>Pad</key><dict><key>VendorID</key><integer>1452</integer>
	<key>ProductIDArray</key><array><integer>613</integer></array>
	<key>ApplePreferenceIdentifier</key><string>com.apple.AppleMultitouchTrackpad</string>
	<key>ApplePreferencesDefaultPreferences</key><dict><key>Clicking</key><integer>0</integer><key>DragLock</key><integer>0</integer></dict>
	<key>DefaultMultitouchProperties</key><dict><key>parser-type</key><integer>1000</integer>
		<key>ForceSupported</key><true/><key>Curves</key><array><dict><key>Index</key><integer>8192</integer></dict></array></dict></dict>
</dict></dict></plist>`

func TestMagicTrackpad(t *testing.T) {
	dt, err := parseDT(tinyMacTree())
	if err != nil {
		t.Fatal(err)
	}
	root := t.TempDir()
	var driver bool // the pad is under the driver that System Settings looks for
	find := func() (*regNode, map[uint64]int) {
		reg := buildMacRegistry(dt)
		if err := addMagicTrackpad(reg, root); err != nil {
			t.Fatal(err)
		}
		var pad *regNode
		driver = false
		seen := map[uint64]int{}
		var visit func(*regNode)
		visit = func(n *regNode) {
			seen[n.id]++
			if n.class == "AppleMultitouchDevice" {
				pad = n
			}
			for _, c := range n.children {
				if c.class == "AppleMultitouchDevice" && n.class == "AppleMultitouchTrackpadHIDEventDriver" {
					driver = true
				}
				visit(c)
			}
		}
		visit(reg)
		return pad, seen
	}
	if pad, _ := find(); pad != nil {
		t.Fatal("a root without the driver has a trackpad")
	}
	file := filepath.Join(root, trackpadDriver)
	if err := os.MkdirAll(filepath.Dir(file), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(file, []byte(trackpadPersonalities), 0o644); err != nil {
		t.Fatal(err)
	}
	pad, seen := find()
	if pad == nil {
		t.Fatal("no trackpad")
	}
	if !driver {
		t.Error("the trackpad's driver is not in the registry")
	}
	if seen[pad.id] != 1 {
		t.Errorf("the trackpad's registry ID %#x is another's too", pad.id)
	}
	for _, want := range (vDict{{"parser-type", vNum(1000)}, {"ForceSupported", vBool(false)},
		{"HIDServiceSupport", vBool(true)}, {"ApplePreferenceIdentifier", vStr("com.apple.AppleMultitouchTrackpad")}}) {
		if got, _ := pad.props.get(want.k); got != want.v {
			t.Errorf("%s = %v, want %v", want.k, got, want.v)
		}
	}
	prefs, _ := pad.props.get("ApplePreferencesDefaultPreferences")
	if d, ok := prefs.(vDict); !ok {
		t.Error("no default preferences")
	} else if tap, _ := d.get("Clicking"); tap != vNum(1) {
		t.Errorf("tap to click is %v", tap)
	}
	curves, _ := pad.props.get("Curves")
	if a, ok := curves.(vArray); !ok || len(a) != 1 {
		t.Errorf("curves = %v", curves)
	}
}
