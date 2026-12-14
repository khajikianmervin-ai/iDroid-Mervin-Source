// SPDX-License-Identifier: GPL-3.0-or-later
//go:build !linux

package snapshot

import (
	"archive/tar"
	"io/fs"
	"errors"
)

// Host tests for the portable stream format. Volume operations run on Android.
func metadata(string, fs.FileInfo, *tar.Header, map[uint64]string) error { return nil }
func restoreAttrs(string, *tar.Header) error                             { return nil }

func Exchange(stage, target string) error {
	return errors.New("atomic exchange unavailable")
}
