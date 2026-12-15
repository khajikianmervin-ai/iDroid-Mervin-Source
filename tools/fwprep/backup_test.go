// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"bytes"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"testing"

	"idroid/tools/fwprep/snapshot"
)

const appTestBundle = "dev.idroid.test"

func appBackupFixture(t *testing.T, bundle, marker string) (string, string) {
	t.Helper()
	volume := t.TempDir()
	dir := filepath.Join(volume, "mobile", "Containers", "Data", "Application", "TEST-UUID")
	if err := os.MkdirAll(dir, 0700); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(dir, mcmMetadataFile), map[string]any{
		"MCMMetadataIdentifier": bundle, "TestMarker": marker,
	}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "payload"), []byte(marker), 0600); err != nil {
		t.Fatal(err)
	}
	return volume, dir
}

func assertAppBackupUnchanged(t *testing.T, dir string, metadata []byte) {
	t.Helper()
	body, err := os.ReadFile(filepath.Join(dir, "payload"))
	if err != nil || string(body) != "live" {
		t.Fatalf("live data changed: %q, %v", body, err)
	}
	got, err := os.ReadFile(filepath.Join(dir, mcmMetadataFile))
	if err != nil || !bytes.Equal(got, metadata) {
		t.Fatalf("live container metadata changed: %v", err)
	}
}

func TestAppBackupRejectsInvalidRestore(t *testing.T) {
	volume, dir := appBackupFixture(t, appTestBundle, "live")
	source, _ := appBackupFixture(t, appTestBundle, "saved")
	var archive bytes.Buffer
	if err := appBackup(source, "", appTestBundle, "phone/build", "password", false, nil, &archive); err != nil {
		t.Fatal(err)
	}
	meta, err := os.ReadFile(filepath.Join(dir, mcmMetadataFile))
	if err != nil {
		t.Fatal(err)
	}
	raw := archive.Bytes()
	damaged := bytes.Clone(raw)
	damaged[len(damaged)/2] ^= 1
	for _, test := range []struct {
		name, password, identity string
		raw                      []byte
	}{
		{"wrong password", "incorrect", "phone/build", raw},
		{"wrong firmware", "password", "phone/other", raw},
		{"truncated", "password", "phone/build", raw[:len(raw)-1]},
		{"tampered", "password", "phone/build", damaged},
		{"trailing bytes", "password", "phone/build", append(bytes.Clone(raw), 0)},
	} {
		t.Run(test.name, func(t *testing.T) {
			stage := filepath.Join(t.TempDir(), "stage")
			if err := appBackup(volume, stage, appTestBundle, test.identity, test.password, true,
				bytes.NewReader(test.raw), io.Discard); err == nil {
				t.Fatal("invalid restore accepted")
			}
			assertAppBackupUnchanged(t, dir, meta)
		})
	}
	// Even an authenticated archive must identify the requested application internally.
	_, other := appBackupFixture(t, "dev.idroid.other", "other")
	var mismatched bytes.Buffer
	if err := snapshot.Export(other, "idroid-v1/phone/build/app/"+appTestBundle, "password", &mismatched); err != nil {
		t.Fatal(err)
	}
	if err := appBackup(volume, filepath.Join(t.TempDir(), "stage"), appTestBundle,
		"phone/build", "password", true, &mismatched, io.Discard); err == nil {
		t.Fatal("mismatched container metadata accepted")
	}
	assertAppBackupUnchanged(t, dir, meta)
}

func TestAppBackupAtomicRestorePreservesTargetMetadata(t *testing.T) {
	if runtime.GOOS != "linux" {
		t.Skip("atomic app restore uses Linux renameat2")
	}
	volume, dir := appBackupFixture(t, appTestBundle, "live")
	source, _ := appBackupFixture(t, appTestBundle, "saved")
	meta, err := os.ReadFile(filepath.Join(dir, mcmMetadataFile))
	if err != nil {
		t.Fatal(err)
	}
	var archive bytes.Buffer
	if err := appBackup(source, "", appTestBundle, "phone/build", "password", false, nil, &archive); err != nil {
		t.Fatal(err)
	}
	stage := filepath.Join(volume, "stage")
	if err := appBackup(volume, stage, appTestBundle, "phone/build", "password", true, &archive, io.Discard); err != nil {
		t.Fatal(err)
	}
	body, err := os.ReadFile(filepath.Join(dir, "payload"))
	if err != nil || string(body) != "saved" {
		t.Fatalf("restore did not install saved data: %q, %v", body, err)
	}
	got, err := os.ReadFile(filepath.Join(dir, mcmMetadataFile))
	if err != nil || !bytes.Equal(got, meta) {
		t.Fatalf("restore replaced target metadata: %v", err)
	}
	liveMeta, err := os.Stat(filepath.Join(dir, mcmMetadataFile))
	if err != nil {
		t.Fatal(err)
	}
	oldMeta, err := os.Stat(filepath.Join(stage, mcmMetadataFile))
	if err != nil {
		t.Fatal(err)
	}
	if os.SameFile(liveMeta, oldMeta) || liveMeta.Mode() != oldMeta.Mode() {
		t.Fatal("restored metadata must be an independent copy with the original mode")
	}
	// Exchange keeps the original live tree at stage until backup's deferred cleanup.
	assertAppBackupUnchanged(t, stage, meta)
}

func TestAppBackupExchangeFailureLeavesTargetIntact(t *testing.T) {
	volume, dir := appBackupFixture(t, appTestBundle, "live")
	meta, err := os.ReadFile(filepath.Join(dir, mcmMetadataFile))
	if err != nil {
		t.Fatal(err)
	}
	if err := snapshot.Exchange(filepath.Join(volume, "missing"), dir); err == nil {
		t.Fatal("exchange with missing stage succeeded")
	}
	assertAppBackupUnchanged(t, dir, meta)
}

func TestAppContainerRejectsSymlinksAndAmbiguousIdentifiers(t *testing.T) {
	volume, dir := appBackupFixture(t, appTestBundle, "live")
	if _, err := appContainer(volume, "../escape"); err == nil {
		t.Fatal("accepted invalid bundle identifier")
	}
	base := filepath.Dir(dir)
	alias := filepath.Join(base, "ALIAS")
	if err := os.Symlink(dir, alias); err != nil {
		t.Fatal(err)
	}
	if got, err := appContainer(volume, appTestBundle); err != nil || got != dir {
		t.Fatalf("container symlink was followed: %q %v", got, err)
	}
	duplicate := filepath.Join(base, "SECOND-UUID")
	if err := os.Mkdir(duplicate, 0700); err != nil {
		t.Fatal(err)
	}
	if err := snapshot.CopyFile(filepath.Join(dir, mcmMetadataFile), filepath.Join(duplicate, mcmMetadataFile)); err != nil {
		t.Fatal(err)
	}
	if _, err := appContainer(volume, appTestBundle); err == nil {
		t.Fatal("accepted two containers with the same bundle identifier")
	}
	if err := os.Remove(filepath.Join(duplicate, mcmMetadataFile)); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(filepath.Join(dir, mcmMetadataFile)); err != nil {
		t.Fatal(err)
	}
	_, external := appBackupFixture(t, appTestBundle, "external")
	if err := os.Symlink(filepath.Join(external, mcmMetadataFile), filepath.Join(dir, mcmMetadataFile)); err != nil {
		t.Fatal(err)
	}
	if _, err := appContainer(volume, appTestBundle); err == nil {
		t.Fatal("metadata symlink did not fail container lookup")
	}
}
