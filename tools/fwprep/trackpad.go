// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"fmt"
	"os"
	"path/filepath"
	"sort"

	"github.com/blacktop/go-plist"
)

// A Mac's Magic Trackpad 2, as Apple's driver publishes it once it has started the pad: the
// AppleMultitouchDevice that MultitouchSupport opens, and that the HID event system runs
// MultitouchHID.plugin for. The pad itself is ikernel's (kernel/magic_trackpad.h).
//
// How the driver has the plugin treat the pad (its acceleration curves, its gestures and
// their defaults) is in the firmware, in the driver's own personality for this product, and
// is taken from there. nil: this root has no such driver.

const trackpadDriver = "System/Library/Extensions/AppleTopCase.kext/Contents/PlugIns/AppleTopCaseDriverV2.kext/Contents/Info.plist"

const (
	trackpadVendor  = 0x05AC
	trackpadProduct = 0x0265
)

// plistValue is a property list's value as the registry keeps it.
func plistValue(v interface{}) (value, error) {
	switch v := v.(type) {
	case string:
		return vStr(v), nil
	case []byte:
		return vData(v), nil
	case bool:
		return vBool(v), nil
	case uint64:
		return vNum(v), nil
	case int64:
		return vNum(uint64(v)), nil
	case []interface{}:
		a := vArray{}
		for _, e := range v {
			x, err := plistValue(e)
			if err != nil {
				return nil, err
			}
			a = append(a, x)
		}
		return a, nil
	case map[string]interface{}:
		keys := make([]string, 0, len(v))
		for k := range v {
			keys = append(keys, k)
		}
		sort.Strings(keys)
		d := vDict{}
		for _, k := range keys {
			x, err := plistValue(v[k])
			if err != nil {
				return nil, fmt.Errorf("%s: %w", k, err)
			}
			d.set(k, x)
		}
		return d, nil
	}
	return nil, fmt.Errorf("a %T has no place in the registry", v)
}

func magicTrackpad(root string, id uint64) (*regNode, error) {
	b, err := os.ReadFile(filepath.Join(root, trackpadDriver))
	if os.IsNotExist(err) {
		return nil, nil
	} else if err != nil {
		return nil, err
	}
	var info struct {
		IOKitPersonalities map[string]map[string]interface{}
	}
	if _, err := plist.Unmarshal(b, &info); err != nil {
		return nil, fmt.Errorf("%s: %w", trackpadDriver, err)
	}
	for _, p := range info.IOKitPersonalities {
		defaults, ok := p["DefaultMultitouchProperties"].(map[string]interface{})
		products, _ := p["ProductIDArray"].([]interface{})
		vendor, _ := p["VendorID"].(uint64)
		if !ok || vendor != trackpadVendor || len(products) != 1 || products[0] != uint64(trackpadProduct) {
			continue
		}
		v, err := plistValue(defaults)
		if err != nil {
			return nil, fmt.Errorf("%s: %w", trackpadDriver, err)
		}
		props := v.(vDict)
		props.del("Reporters")
		for _, k := range []string{"ApplePreferenceIdentifier", "ApplePreferenceCapability", "ApplePreferencesDefaultPreferences"} {
			if x, ok := p[k]; ok {
				if v, err = plistValue(x); err != nil {
					return nil, fmt.Errorf("%s: %w", trackpadDriver, err)
				}
				props.set(k, v)
			}
		}
		// A glass screen is tapped: there is nothing to press.
		if x, i := props.get("ApplePreferencesDefaultPreferences"); i >= 0 {
			if d, ok := x.(vDict); ok {
				d.set("Clicking", vNum(1))
				props.set("ApplePreferencesDefaultPreferences", d)
				// What the plugin starts by, until a user's own settings are handed to it.
				props.set("MultitouchPreferences", d)
			}
		}
		for _, e := range (vDict{
			{"IOClass", vStr("AppleMultitouchDevice")},
			{"IOUserClientClass", vStr("AppleMultitouchDeviceUserClient")},
			{"IOCFPlugInTypes", vDict{{"0516B563-B15B-11DA-96EB-0014519758EF",
				vStr("AppleMultitouchDriver.kext/Contents/PlugIns/MultitouchHID.plugin")}}},
			{"HIDServiceSupport", vBool(true)},
			{"Transport", vStr("USB")}, {"Product", vStr("Magic Trackpad")}, {"Manufacturer", vStr("Apple Inc.")},
			{"VendorID", vNum(trackpadVendor)}, {"ProductID", vNum(trackpadProduct)}, {"LocationID", vNum(0x01200000)},
			{"SerialNumber", vStr("iDroid")}, {"Multitouch Serial Number", vStr("iDroid")},
			{"Multitouch ID", vNum(0x0D1D0265)}, {"Driver is Ready", vBool(true)},
			{"Family ID", vNum(0x81)}, {"bcdVersion", vNum(0x0220)}, {"Endianness", vNum(1)},
			{"Sensor Rows", vNum(0x16)}, {"Sensor Columns", vNum(0x1E)},
			{"Sensor Surface Width", vNum(16000)}, {"Sensor Surface Height", vNum(11490)},
			{"Sensor Surface Descriptor", vData{0x80, 0x3e, 0, 0, 0xe2, 0x2c, 0, 0, 0x44, 0xe3, 0x52, 0xff, 0xbd, 0x1e, 0xe4, 0x26}},
			{"Sensor Region Descriptor", vData{2, 1, 0, 0x14, 1, 0, 0x1e, 0, 2, 0x14, 2, 1, 0x0e, 2, 0}},
			{"Sensor Region Param", vData{0, 0, 5, 0, 0xfc, 1}},
			{"Max Packet Size", vNum(512)},
			// The actuator under a pad's glass is a device of its own, which is not here, and
			// without it the plugin makes no clicks: they are the kernel driver's to post
			// (ikernel's pad_from_host).
			{"ActuationSupported", vBool(false)}, {"ForceSupported", vBool(false)},
		}) {
			props.set(e.k, e.v)
		}
		return &regNode{name: "AppleMultitouchDevice", class: "AppleMultitouchDevice",
			chain: cat(base, "AppleMultitouchDevice"), planes: 1, id: id, props: props}, nil
	}
	return nil, nil
}

// addMagicTrackpad puts the root's trackpad in a Mac's registry.
func addMagicTrackpad(reg *regNode, root string) error {
	var last uint64
	var platform *regNode
	var visit func(*regNode)
	visit = func(n *regNode) {
		last = max(last, n.id)
		if n.class == "AppleARMPE" {
			platform = n
		}
		for _, c := range n.children {
			visit(c)
		}
	}
	visit(reg)
	if platform == nil {
		return nil
	}
	pad, err := magicTrackpad(root, last+1)
	if pad == nil {
		return err
	}
	// The driver that published it. System Settings has a Trackpad pane, with the tracking
	// speed and Tap to click, only where this class is.
	const driver = "AppleMultitouchTrackpadHIDEventDriver"
	platform.children = append(platform.children, &regNode{name: driver, class: driver,
		chain: cat(base, driver), planes: 1, id: last + 2, children: []*regNode{pad}, props: vDict{
			{"IOClass", vStr(driver)}, {"IOProviderClass", vStr("IOHIDInterface")},
			{"CFBundleIdentifier", vStr("com.apple.driver.AppleTopCaseHIDEventDriver")},
			{"Transport", vStr("USB")}, {"Product", vStr("Magic Trackpad")}, {"Manufacturer", vStr("Apple Inc.")},
			{"VendorID", vNum(trackpadVendor)}, {"ProductID", vNum(trackpadProduct)}, {"LocationID", vNum(0x01200000)},
			{"TrackpadEmbedded", vBool(false)}, {"MTEventSource", vBool(true)},
			// The events are the AppleMultitouchDevice's.
			{"HIDServiceSupport", vBool(false)},
		}})
	return nil
}
