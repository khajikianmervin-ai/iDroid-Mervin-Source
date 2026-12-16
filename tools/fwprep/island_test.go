// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"errors"
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

// islandRoot is a root whose SpringBoard defaults have one setting of the user's and what is given.
func islandRoot(t *testing.T, prefs map[string]any) string {
	t.Helper()
	root := t.TempDir()
	all := map[string]any{"SBUserSetting": true}
	for k, v := range prefs {
		all[k] = v
	}
	b, err := plist.Marshal(all, plist.BinaryFormat)
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(root, springBoardPrefs)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, b, 0o600); err != nil {
		t.Fatal(err)
	}
	return root
}

func setIsland(t *testing.T, root string, on bool) {
	t.Helper()
	if err := applyIsland(root, on); err != nil {
		t.Fatalf("island %v: %v", on, err)
	}
}

// checkIsland checks the fill default (nil: absent), the user's setting, and whether there is a stamp.
func checkIsland(t *testing.T, root, when string, fill any, stamp bool) {
	t.Helper()
	prefs, mode, err := readPlistMap(filepath.Join(root, springBoardPrefs))
	if err != nil {
		t.Fatal(err)
	}
	if got, ok := prefs[islandFillOnGPU]; got != fill || ok != (fill != nil) {
		t.Fatalf("%s: fill %v (present %v), want %v", when, got, ok, fill)
	}
	if prefs["SBUserSetting"] != true || mode != 0o600 {
		t.Fatalf("%s: the user's defaults were not kept (%v, mode %v)", when, prefs, mode)
	}
	if _, err := os.Stat(filepath.Join(root, islandStamp)); (err == nil) != stamp {
		t.Fatalf("%s: stamp: %v, want one: %v", when, err, stamp)
	}
}

// On, again and off gives back what was there: no default, or the user's own false or true.
func TestIslandOnOff(t *testing.T) {
	for name, before := range map[string]any{"absent": nil, "false": false, "true": true} {
		t.Run(name, func(t *testing.T) {
			prefs := map[string]any{}
			if before != nil {
				prefs[islandFillOnGPU] = before
			}
			root := islandRoot(t, prefs)
			setIsland(t, root, true)
			checkIsland(t, root, "on", true, before != true)
			was, _ := os.Stat(filepath.Join(root, springBoardPrefs))
			setIsland(t, root, true)
			if is, _ := os.Stat(filepath.Join(root, springBoardPrefs)); !is.ModTime().Equal(was.ModTime()) {
				t.Fatal("a second run wrote the defaults again")
			}
			setIsland(t, root, false)
			checkIsland(t, root, "off", before, false)
		})
	}
}

// Off on a root it never touched changes nothing, a default the user had set included.
func TestIslandOffUntouched(t *testing.T) {
	root := islandRoot(t, map[string]any{islandFillOnGPU: true})
	setIsland(t, root, false)
	checkIsland(t, root, "off", true, false)
}

// A Data volume SpringBoard has not written its defaults on yet gets them from here.
func TestIslandNoDefaultsYet(t *testing.T) {
	root := t.TempDir()
	setIsland(t, root, true)
	prefs, _, err := readPlistMap(filepath.Join(root, springBoardPrefs))
	if err != nil || prefs[islandFillOnGPU] != true {
		t.Fatalf("defaults %v, %v", prefs, err)
	}
}

func TestIslandUnreadableDefaults(t *testing.T) {
	root := islandRoot(t, nil)
	if err := os.WriteFile(filepath.Join(root, springBoardPrefs), []byte("not a plist"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := applyIsland(root, true); err == nil {
		t.Fatal("unreadable defaults were taken")
	}
	if _, err := os.Stat(filepath.Join(root, islandStamp)); !os.IsNotExist(err) {
		t.Fatal("a stamp for a change that was not made")
	}
}

// A failed write of the defaults leaves the stamp, written first, so that a later run on or
// off finishes the work and off still gives back what was there.
func TestIslandWriteFailure(t *testing.T) {
	root := islandRoot(t, nil)
	full := false
	orig := writeIslandFile
	t.Cleanup(func() { writeIslandFile = orig })
	writeIslandFile = func(path string, data []byte, mode os.FileMode) error {
		if full && path == filepath.Join(root, springBoardPrefs) {
			return errors.New("no space left on device")
		}
		return orig(path, data, mode)
	}
	full = true
	if err := applyIsland(root, true); err == nil {
		t.Fatal("the failure was not reported")
	}
	checkIsland(t, root, "failed on", nil, true)
	full = false
	setIsland(t, root, true)
	checkIsland(t, root, "on", true, true)
	full = true
	if err := applyIsland(root, false); err == nil {
		t.Fatal("the failure was not reported")
	}
	checkIsland(t, root, "failed off", true, true)
	full = false
	setIsland(t, root, false)
	checkIsland(t, root, "off", nil, false)
}
