// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"

	"github.com/blacktop/go-plist"
)

// The Dynamic Island on the iPhone's firmware, an option of the app's Settings:
// the app boots an iPhone 14 Pro's display (PhoneDisplay.java), and ikernel has the island with
// it (kernel/iokit.cpp). What is left for `fwprep island`, which the app runs before each boot
// of the phone, is one default of SpringBoard's.
//
// The island's idle pill is a CAGainMapLayer: on the phone's display its black comes from the
// display's gain map, which ikernel's framebuffer does not carry, so the pill would show only
// while it moves. SBAlwaysRenderSystemApertureFillOnGPU has SpringBoard render the fill into
// the frame instead.
//
// What was there before is kept in a stamp, written before the defaults are, so that turning
// the option off puts it back even after a failure in between.

const (
	islandStamp      = "private/var/idroid/island.json"
	springBoardPrefs = "private/var/mobile/Library/Preferences/com.apple.springboard.plist"
	islandFillOnGPU  = "SBAlwaysRenderSystemApertureFillOnGPU"
)

// savedBool records a boolean key's prior state before fwprep set it to true:
// "" means untouched (never seen, or already true); "absent" means the key was not present;
// "false" means it was present and not true.
type savedBool string

const (
	boolUnchanged savedBool = ""
	boolAbsent    savedBool = "absent"
	boolFalse     savedBool = "false"
)

type islandState struct {
	Fill savedBool `json:"fill,omitempty"` // islandFillOnGPU before, when changed
}

// writeIslandFile is overridden in tests to inject write failures and inspect write ordering.
var writeIslandFile = writeFileAtomicMode

func islandCmd(args []string) error {
	fl := flag.NewFlagSet("island", flag.ExitOnError)
	root := fl.String("root", "", "the root")
	on := fl.String("on", "", "yes or no")
	fl.Parse(args)
	if *root == "" || fl.NArg() != 0 || (*on != "yes" && *on != "no") {
		usage()
	}
	return applyIsland(*root, *on == "yes")
}

// applyIsland makes the root's SpringBoard default what on says, writing nothing where it is already.
func applyIsland(root string, on bool) error {
	stampPath := filepath.Join(root, islandStamp)
	prefsPath := filepath.Join(root, springBoardPrefs)
	var st islandState
	if raw, err := os.ReadFile(stampPath); err == nil {
		if err := json.Unmarshal(raw, &st); err != nil {
			return fmt.Errorf("island stamp: %w", err)
		}
	} else if !os.IsNotExist(err) {
		return err
	} else if !on {
		return nil // never turned on here
	}
	prefs, mode, err := readPlistMap(prefsPath)
	if os.IsNotExist(err) {
		prefs, mode = map[string]any{}, 0o600
	} else if err != nil {
		return fmt.Errorf("SpringBoard's defaults: %w", err)
	}
	if applySavedBool(prefs, islandFillOnGPU, on, &st.Fill) {
		out, err := plist.Marshal(prefs, plist.BinaryFormat)
		if err != nil {
			return err
		}
		if on {
			b, err := json.Marshal(st)
			if err != nil {
				return err
			}
			if err := os.MkdirAll(filepath.Dir(stampPath), 0o755); err != nil {
				return err
			}
			if err := writeIslandFile(stampPath, b, 0o644); err != nil {
				return err
			}
		}
		if err := os.MkdirAll(filepath.Dir(prefsPath), 0o755); err != nil {
			return err
		}
		if err := writeIslandFile(prefsPath, out, mode); err != nil {
			return fmt.Errorf("SpringBoard's defaults: %w", err)
		}
	} else if on {
		return nil
	}
	if on {
		fmt.Println("island on")
		return nil
	}
	if err := os.Remove(stampPath); err != nil && !os.IsNotExist(err) {
		return err
	}
	fmt.Println("island off")
	return nil
}

// applySavedBool sets m[key] to true when on (recording its prior state in saved if not yet
// recorded), or restores it from saved when off. Reports whether m changed.
func applySavedBool(m map[string]any, key string, on bool, saved *savedBool) bool {
	v, present := m[key]
	b, _ := v.(bool)
	if on {
		if b {
			return false
		}
		if *saved == boolUnchanged {
			if !present {
				*saved = boolAbsent
			} else {
				*saved = boolFalse
			}
		}
		m[key] = true
		return true
	}
	if !b {
		return false
	}
	switch *saved {
	case boolAbsent:
		delete(m, key)
		return true
	case boolFalse:
		m[key] = false
		return true
	default:
		return false
	}
}

// readPlistMap reads a property list whose top is a dictionary, and the file's mode.
func readPlistMap(path string) (map[string]any, os.FileMode, error) {
	fi, err := os.Stat(path)
	if err != nil {
		return nil, 0, err
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, 0, err
	}
	m := map[string]any{}
	if _, err := plist.Unmarshal(raw, &m); err != nil {
		return nil, 0, err
	}
	return m, fi.Mode().Perm(), nil
}
