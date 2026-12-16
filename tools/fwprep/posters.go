// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
)

// PosterBoard keeps each poster as a directory
// PRBPosterExtensionDataStore/<n>/Extensions/<provider>/configurations/<UUID>, with its role
// in one file and the identifier of the descriptor it was made from in another. It takes
// every StandBy (ambient role) Clock configuration to have the second: PBFAmbientRoleCoordinator
// makes a PRPosterDescriptor from the configuration's path when it finalizes a change, and
// -[PRPosterDescriptor _initWithPath:] asserts on a path without a descriptorIdentifier
// ("descriptors must have descriptorIdentifiers"). PosterBoard then dies each time it starts,
// for as long as iOS runs, and the configuration stays for the next boot.
//
// quarantineBrokenPosters (`fwprep job`, before every boot) moves such a configuration out of
// the store into brokenPostersDir; PosterBoard passes over a poster it no longer finds.
// Nothing is deleted, and only an ambient Clock configuration with no identifier is touched.
const (
	brokenPostersDir  = "private/var/mobile/Library/iDroidBrokenPosters"
	clockPosterID     = "com.apple.ClockPoster.ClockPosterExtension"
	ambientPosterRole = "PRPosterRoleAmbient"
	posterRoleFile    = "com.apple.posterkit.role.identifier"
	posterDescIDFile  = "com.apple.posterkit.provider.descriptor.identifier"
)

func quarantineBrokenPosters(root string) error {
	// Globbed inside the root, so that nothing in its own path is read as a pattern.
	found, err := fs.Glob(os.DirFS(root), "private/var/mobile/Library/Application Support/"+
		"PRBPosterExtensionDataStore/*/Extensions/"+clockPosterID+"/configurations/*")
	if err != nil {
		return err
	}
	for _, rel := range found {
		dir := filepath.Join(root, filepath.FromSlash(rel))
		role, err := os.ReadFile(filepath.Join(dir, posterRoleFile))
		if err != nil || strings.TrimSpace(string(role)) != ambientPosterRole {
			continue
		}
		// Only a configuration that is there to be loaded: one with its versions.
		if info, err := os.Stat(filepath.Join(dir, "versions")); err != nil || !info.IsDir() {
			continue
		}
		id, err := os.ReadFile(filepath.Join(dir, posterDescIDFile))
		if err == nil && len(id) > 0 {
			continue
		}
		if err != nil && !os.IsNotExist(err) {
			return err
		}
		dst := filepath.Join(root, brokenPostersDir, filepath.Base(dir))
		if err := moveReplace(dir, dst); err != nil {
			return err
		}
		fmt.Println("moved aside StandBy poster without a descriptor identifier:", filepath.Base(dir))
	}
	return nil
}
