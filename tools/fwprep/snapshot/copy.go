// SPDX-License-Identifier: GPL-3.0-or-later
package snapshot

import (
	"archive/tar"
	"errors"
	"io"
	"os"
)

// CopyFile preserves the portable mode and user xattrs used by volume archives.
// It does not require Android to permit hard links. The destination must not exist.
func CopyFile(source, target string) error {
	info, err := os.Lstat(source)
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() {
		return errors.New("not a regular metadata file")
	}
	header, err := tar.FileInfoHeader(info, "")
	if err != nil {
		return err
	}
	if err = metadata(source, info, header, map[uint64]string{}); err != nil {
		return err
	}
	src, err := os.Open(source)
	if err != nil {
		return err
	}
	dst, err := os.OpenFile(target, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		src.Close()
		return err
	}
	_, err = io.Copy(dst, src)
	if err = errors.Join(err, dst.Sync(), dst.Close(), src.Close()); err != nil {
		return err
	}
	return apply(target, header)
}
