// SPDX-License-Identifier: GPL-3.0-or-later

package main

// IOKit services of packages (experimental; kernel/iokit_package.h has the other half).
// A package of the rootless bootstrap publishes an IOKit service with a manifest, a
// property list in /var/jb/Library/idroid/IOKitServices:
//
//	IOClass            the service's class, by which clients match it (required)
//	Socket             the Unix socket, under /var/jb, on which the package's daemon answers
//	                   what clients ask of the service (required)
//	IOUserClientClass  the class of its connections (IOClass + "UserClient" if absent)
//	Properties         the service's other properties: strings, integers, booleans, data,
//	                   arrays and dictionaries of them
//
// `fwprep job -packages`, which the app runs before a boot with the Sileo setting on,
// makes of the manifests the file ikernel reads when a process first asks for the
// registry; without -packages the file is removed. ikernel has no reader of property
// lists, and decides itself which classes the system already has: a manifest for one of
// those is left out there.

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"github.com/blacktop/go-plist"
)

const (
	packageServiceDir   = "/var/jb/Library/idroid/IOKitServices"
	packageServicesPath = "System/Library/Caches/idroid/package-services.bin"
	// A manifest is small; so is a class's name, and a socket's path has to fit an address.
	packageServiceMaxSize = 256 << 10
	packageServiceMaxName = 127
	packageServiceMaxPath = 100
)

// What a manifest may not set among Properties: they are the service's identity, set from
// its other keys.
var packageServiceOwnKeys = map[string]bool{
	"IOClass": true, "IOProviderClass": true, "IOMatchCategory": true, "IOUserClientClass": true,
}

type packageService struct {
	class, socket string
	props         vDict
}

func isClassName(s string) bool {
	if s == "" || len(s) > packageServiceMaxName {
		return false
	}
	for _, c := range s {
		if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '_' || c == '.' || c == '-') {
			return false
		}
	}
	return true
}

// registryValue is a property list's value as the registry has it. Dictionaries keep the
// order of their keys' names, so the same manifest makes the same file.
func registryValue(v any, depth int) (value, error) {
	if depth > 8 {
		return nil, fmt.Errorf("nested too deep")
	}
	switch x := v.(type) {
	case string:
		return vStr(x), nil
	case []byte:
		return vData(x), nil
	case bool:
		return vBool(x), nil
	case uint64:
		return vNum(x), nil
	case int64:
		return vNum(uint64(x)), nil
	case []any:
		out := vArray{}
		for _, item := range x {
			e, err := registryValue(item, depth+1)
			if err != nil {
				return nil, err
			}
			out = append(out, e)
		}
		return out, nil
	case map[string]any:
		keys := make([]string, 0, len(x))
		for k := range x {
			keys = append(keys, k)
		}
		sort.Strings(keys)
		out := vDict{}
		for _, k := range keys {
			e, err := registryValue(x[k], depth+1)
			if err != nil {
				return nil, fmt.Errorf("%s: %w", k, err)
			}
			out = append(out, kv{k, e})
		}
		return out, nil
	}
	return nil, fmt.Errorf("a value of a kind the registry does not have (%T)", v)
}

func readPackageService(path string) (*packageService, error) {
	st, err := os.Lstat(path)
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() || st.Size() > packageServiceMaxSize {
		return nil, fmt.Errorf("not a manifest's file")
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return nil, fmt.Errorf("not a property list: %w", err)
	}
	class, _ := doc["IOClass"].(string)
	if !isClassName(class) {
		return nil, fmt.Errorf("no IOClass that is a class's name")
	}
	client, there := doc["IOUserClientClass"].(string)
	if !there {
		client = class + "UserClient"
	}
	if !isClassName(client) {
		return nil, fmt.Errorf("IOUserClientClass is not a class's name")
	}
	socket, _ := doc["Socket"].(string)
	if !strings.HasPrefix(socket, "/var/jb/") || len(socket) > packageServiceMaxPath ||
		filepath.Clean(socket) != socket || strings.ContainsRune(socket, 0) {
		return nil, fmt.Errorf("no Socket that is a path under /var/jb")
	}
	props := vDict{{"IOClass", vStr(class)}, {"IOProviderClass", vStr("IOResources")},
		{"IOMatchCategory", vStr(class)}, {"IOUserClientClass", vStr(client)}}
	if more, there := doc["Properties"]; there {
		dict, ok := more.(map[string]any)
		if !ok {
			return nil, fmt.Errorf("Properties is not a dictionary")
		}
		v, err := registryValue(dict, 0)
		if err != nil {
			return nil, fmt.Errorf("Properties: %w", err)
		}
		for _, e := range v.(vDict) {
			if packageServiceOwnKeys[e.k] {
				return nil, fmt.Errorf("Properties sets %s", e.k)
			}
			props = append(props, e)
		}
	}
	return &packageService{class: class, socket: socket, props: props}, nil
}

// packageServices reads the manifests, in their files' order. Of two for one class the
// first is kept.
func packageServices(root string) []*packageService {
	dir := filepath.Join(root, "private", packageServiceDir)
	entries, err := os.ReadDir(dir) // (sorted by name)
	if err != nil {
		return nil
	}
	var out []*packageService
	classes := map[string]string{}
	for _, e := range entries {
		name := e.Name()
		if !strings.HasSuffix(name, ".plist") {
			continue
		}
		svc, err := readPackageService(filepath.Join(dir, name))
		if err != nil {
			fmt.Printf("package service %s left out: %v\n", name, err)
			continue
		}
		if first, taken := classes[svc.class]; taken {
			fmt.Printf("package service %s left out: the class %s is %s's\n", name, svc.class, first)
			continue
		}
		classes[svc.class] = name
		out = append(out, svc)
		fmt.Printf("package service %s: %s on %s\n", name, svc.class, svc.socket)
	}
	return out
}

// syncPackageServices writes the file of the packages' services (enable), or removes it.
func syncPackageServices(root string, enable bool) error {
	path := filepath.Join(root, packageServicesPath)
	var want []byte
	if enable {
		if services := packageServices(root); len(services) > 0 {
			list := vArray{}
			for _, s := range services {
				list = append(list, vDict{{"class", vStr(s.class)}, {"socket", vStr(s.socket)}, {"props", s.props}})
			}
			want = serializeRegistry(vDict{{"services", list}})
		}
	}
	have, err := os.ReadFile(path)
	if err != nil && !os.IsNotExist(err) {
		return err
	}
	if want == nil {
		if os.IsNotExist(err) {
			return nil
		}
		return os.Remove(path)
	}
	if err == nil && bytes.Equal(have, want) {
		return nil
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	return writeFileAtomic(path, want)
}
