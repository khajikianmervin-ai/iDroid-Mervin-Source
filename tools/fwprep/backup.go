// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"

	"idroid/tools/fwprep/snapshot"

	"github.com/blacktop/go-plist"
)

func backupKey(identity string, full bool) string {
	return fmt.Sprintf("idroid-v1/%s/full=%t", identity, full)
}

func backupPassword(in *bufio.Reader) (string, error) {
	line, err := in.ReadString('\n')
	if err != nil || len(line) < 9 {
		return "", errors.New("missing password")
	}
	return strings.TrimSuffix(line, "\n"), nil
}

func verifyBackup(identity string, in *bufio.Reader, out io.Writer) error {
	password, err := backupPassword(in)
	if err != nil {
		return err
	}
	full, size, err := snapshot.Verify(in, password, backupKey(identity, true), backupKey(identity, false))
	if errors.Is(err, snapshot.ErrAuthentication) {
		return errors.New("authentication")
	}
	if err != nil {
		return errors.New("invalid")
	}
	kind := "data"
	if full {
		kind = "full"
	}
	_, err = fmt.Fprintln(out, kind, size)
	return err
}

// stdin starts with the password line (never expose it in argv or logs).
// stdout is binary for exports. Only verification may run alongside a live guest.
func backup(args []string) error {
	// 校验只读输入流，必须在访问系统目录和清理暂存文件之前返回。
	if len(args) > 0 && args[0] == "verify" {
		if len(args) != 2 {
			return errors.New("expected verify and firmware identity")
		}
		return verifyBackup(args[1], bufio.NewReader(os.Stdin), os.Stdout)
	}
	appOp := len(args) > 0 && (args[0] == "save-app" || args[0] == "restore-app")
	if appOp && len(args) != 4 || !appOp && len(args) != 3 {
		return errors.New("expected operation, firmware identity and kernel")
	}
	// A clone has no pipe traffic. Do not keep copying after Android kills its UI.
	parent := os.Getppid()
	go func() {
		for {
			time.Sleep(time.Second)
			if os.Getppid() != parent {
				os.Exit(1)
			}
		}
	}()
	op, identity, kernel := args[0], args[1], args[2]
	home, err := os.Getwd()
	if err != nil {
		return err
	}
	root := filepath.Join(home, "root")
	stage := filepath.Join(home, "backup.stage")
	full := strings.HasSuffix(op, "-full")
	dir := root
	if !full {
		dir = filepath.Join(root, "private/var")
	}
	if op != "restore-full" && op != "rollback-full" {
		for _, p := range []string{root, filepath.Join(root, "private"), filepath.Join(root, "private/var")} {
			if st, e := os.Lstat(p); e != nil || !st.IsDir() {
				return errors.New("missing data volume")
			}
		}
	}
	if op == "rollback-full" {
		if info, e := os.Lstat(root); e != nil || !info.IsDir() {
			return errors.New("missing system root")
		}
	}
	if err = os.RemoveAll(stage); err != nil {
		return err
	}
	committed := false
	defer func() {
		if !committed {
			os.RemoveAll(stage)
		}
	}()
	if op == "clone" {
		err = snapshot.Clone(dir, stage)
		committed = err == nil
		return err
	}
	in := bufio.NewReader(os.Stdin)
	password, err := backupPassword(in)
	if err != nil {
		return err
	}
	if appOp {
		return appBackup(dir, stage, args[3], identity, password, op == "restore-app", in, os.Stdout)
	}
	key := backupKey(identity, full)
	switch op {
	case "save-full", "save-data":
		return snapshot.Export(dir, key, password, os.Stdout)
	case "restore-full", "restore-data", "rollback-full":
		if op == "restore-full" {
			if _, err = os.Lstat(root); !os.IsNotExist(err) {
				return errors.New("existing system protected")
			}
		}
		if err = snapshot.Import(stage, key, password, in); err != nil {
			return err
		}
		vol := stage
		if full {
			vol = filepath.Join(stage, "private/var")
			for _, path := range []string{"private", "private/var", "sbin", "sbin/launchd"} {
				st, e := os.Lstat(filepath.Join(stage, path))
				if e != nil || (path == "sbin/launchd" && (!st.Mode().IsRegular() || st.Mode().Perm()&0111 == 0)) ||
					(path != "sbin/launchd" && !st.IsDir()) {
					return errors.New("invalid system tree")
				}
			}
		}
		if st, e := os.Lstat(filepath.Join(vol, "mobile")); e != nil || !st.IsDir() {
			return errors.New("invalid data volume")
		}
		if full {
			// The firmware links sbin/newfs_apfs into System/Library. Resolve
			// relative links inside the restored root, never against Android.
			tree, e := os.OpenRoot(stage)
			if e != nil {
				return e
			}
			tool, e := tree.Stat("sbin/newfs_apfs")
			tree.Close()
			if e != nil || !tool.Mode().IsRegular() || tool.Mode().Perm()&0111 == 0 {
				return errors.New("invalid APFS formatter")
			}
			if err = makeDisk(stage, kernel); err != nil {
				return err
			}
			if op == "rollback-full" {
				return snapshot.Exchange(stage, root)
			}
			return os.Rename(stage, root)
		}
		committed = true
		return nil
	default:
		return errors.New("unknown backup operation")
	}
}

var backupBundle = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9.-]{0,254}$`)

func containerIdentifier(dir string) (string, error) {
	path := filepath.Join(dir, mcmMetadataFile)
	st, err := os.Lstat(path)
	if err != nil || !st.Mode().IsRegular() || st.Size() > 1<<20 {
		return "", errors.New("missing application metadata")
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return "", err
	}
	var meta map[string]any
	if _, err = plist.Unmarshal(raw, &meta); err != nil {
		return "", err
	}
	id, _ := meta["MCMMetadataIdentifier"].(string)
	return id, nil
}

func appContainer(volume, bundle string) (string, error) {
	if !backupBundle.MatchString(bundle) {
		return "", errors.New("invalid bundle identifier")
	}
	base := volume
	for _, part := range []string{"mobile", "Containers", "Data", "Application"} {
		base = filepath.Join(base, part)
		if st, err := os.Lstat(base); err != nil || !st.IsDir() {
			return "", errors.New("application data unavailable")
		}
	}
	entries, err := os.ReadDir(base)
	if err != nil {
		return "", err
	}
	var found string
	for _, entry := range entries {
		if !entry.IsDir() || strings.HasPrefix(entry.Name(), ".") {
			continue
		}
		dir := filepath.Join(base, entry.Name())
		if id, e := containerIdentifier(dir); e == nil && id == bundle {
			if found != "" {
				return "", errors.New("multiple containers for this application")
			}
			found = dir
		}
	}
	if found == "" {
		return "", errors.New("application container not found")
	}
	return found, nil
}

func appBackup(volume, stage, bundle, identity, password string, restore bool, in io.Reader, out io.Writer) error {
	dir, err := appContainer(volume, bundle)
	if err != nil {
		return err
	}
	key := "idroid-v1/" + identity + "/app/" + bundle
	if !restore {
		return snapshot.Export(dir, key, password, out)
	}
	if err = snapshot.Import(stage, key, password, in); err != nil {
		return err
	}
	if id, e := containerIdentifier(stage); e != nil || id != bundle {
		return errors.New("application metadata mismatch")
	}
	meta := filepath.Join(stage, mcmMetadataFile)
	if err = os.Remove(meta); err != nil {
		return err
	}
	if err = os.Link(filepath.Join(dir, mcmMetadataFile), meta); err != nil {
		return fmt.Errorf("cannot preserve application metadata: %w", err)
	}
	return snapshot.Exchange(stage, dir)
}
