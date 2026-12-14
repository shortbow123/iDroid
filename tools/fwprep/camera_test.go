// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestCameraInstallAndUpgrade(t *testing.T) {
	root := t.TempDir()
	profilePath := filepath.Join(root, cameraProfile)
	if err := os.MkdirAll(filepath.Dir(profilePath), 0755); err != nil {
		t.Fatal(err)
	}
	var devices []any
	for _, name := range []string{"Back Camera", "Front Camera"} {
		devices = append(devices, map[string]any{"uniqueName": name, "MultiStream": map[string]any{"AVCaptureSessionPresets": map[string]any{"Common": map[string]any{}, "Photo": map[string]any{}, "Video": map[string]any{}}}})
	}
	if err := writePlist(profilePath, map[string]any{
		"AVCaptureDevices": devices,
		"AVCaptureDeviceCommonSettings": map[string]any{
			"initialMemoryPoolSizeDistributionsMB": map[string]any{"Default": 100, "RealTime": 200, "WriteCombine": 50},
			"BackgroundBlurSupported":              true,
			"SemanticRenderingVersion":             3,
			"softISPSupported":                     true,
		},
	}); err != nil {
		t.Fatal(err)
	}
	tree := filepath.Join(t.TempDir(), "DeviceTree")
	if err := os.WriteFile(tree, tinyTree(), 0644); err != nil {
		t.Fatal(err)
	}
	if err := installRegistry(root, tree); err != nil {
		t.Fatal(err)
	}
	// Older local IPSW installs retain only the generated registry.
	if err := os.Remove(filepath.Join(root, registryDir, registryTree)); err != nil {
		t.Fatal(err)
	}
	module := filepath.Join(t.TempDir(), "provider")
	caps := filepath.Join(t.TempDir(), "caps.json")
	run := func(payload, inventory string) {
		t.Helper()
		if err := os.WriteFile(module, []byte(payload), 0644); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(caps, []byte(inventory), 0644); err != nil {
			t.Fatal(err)
		}
		if err := cameraCmd([]string{root, module, caps}); err != nil {
			t.Fatal(err)
		}
	}
	read := func(path string) []byte {
		t.Helper()
		b, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		return b
	}
	original := read(profilePath)
	rear := `{"Back Camera":{"width":4096,"height":3072}}`
	both := `{"Back Camera":{"width":4096,"height":3072},"Front Camera":{"width":3264,"height":2448}}`
	run("first", rear)
	registry := filepath.Join(root, registryDir, registryFile)
	first := read(registry)
	run("first", rear)
	if !bytes.Equal(first, read(registry)) {
		t.Fatal("second boot changed service IDs or duplicated services")
	}
	pref := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.camera.plist")
	var defaults struct {
		CAMUserPreferenceCaptureEncodingBehavior                           int
		CAMUserPreferenceDidPerformSpatialOverCaptureHighEfficiencyUpgrade bool
	}
	if _, err := plist.Unmarshal(read(pref), &defaults); err != nil || defaults.CAMUserPreferenceCaptureEncodingBehavior != 1 || !defaults.CAMUserPreferenceDidPerformSpatialOverCaptureHighEfficiencyUpgrade {
		t.Fatalf("first-launch encoding preferences = %+v, error %v", defaults, err)
	}
	if err := writePlist(pref, map[string]any{"CAMUserPreferenceCaptureEncodingBehavior": 2, "other": true}); err != nil {
		t.Fatal(err)
	}
	chosen := read(pref)
	run("updated", both)
	if !bytes.Equal(chosen, read(pref)) {
		t.Fatal("upgrade replaced user preferences")
	}
	if !bytes.Equal(original, read(profilePath+".idroid-original")) {
		t.Fatal("upgrade replaced source profile")
	}
	if string(read(filepath.Join(root, "System/Library/MediaCapture/ISP.mediacapture"))) != "updated" {
		t.Fatal("provider was not upgraded")
	}
	var got map[string]any
	if _, err := plist.Unmarshal(read(profilePath), &got); err != nil {
		t.Fatal(err)
	}
	if len(got["AVCaptureDevices"].([]any)) != 2 {
		t.Fatal("upgrade lost the front camera")
	}
	common := got["AVCaptureDeviceCommonSettings"].(map[string]any)
	pools := common["initialMemoryPoolSizeDistributionsMB"].(map[string]any)
	if pools["RealTime"] != uint64(24) || common["BackgroundBlurSupported"] != false || common["SemanticRenderingVersion"] != uint64(0) {
		t.Fatalf("common camera settings not trimmed: %#v", common)
	}
	for _, class := range []string{"AppleCamera", "AppleM2ScalerCSCDriver"} {
		if !bytes.Contains(first, []byte(class)) {
			t.Fatalf("missing registry class %s", class)
		}
	}
}

func TestCameraOffAndOnAgain(t *testing.T) {
	root := t.TempDir()
	profilePath := filepath.Join(root, cameraProfile)
	if err := os.MkdirAll(filepath.Dir(profilePath), 0755); err != nil {
		t.Fatal(err)
	}
	var devices []any
	for _, name := range []string{"Back Camera", "Front Camera"} {
		devices = append(devices, map[string]any{"uniqueName": name, "MultiStream": map[string]any{"AVCaptureSessionPresets": map[string]any{"Common": map[string]any{}, "Photo": map[string]any{}, "Video": map[string]any{}}}})
	}
	if err := writePlist(profilePath, map[string]any{
		"AVCaptureDevices":              devices,
		"AVCaptureDeviceCommonSettings": map[string]any{"initialMemoryPoolSizeDistributionsMB": map[string]any{"RealTime": 200}},
	}); err != nil {
		t.Fatal(err)
	}
	tree := filepath.Join(t.TempDir(), "DeviceTree")
	if err := os.WriteFile(tree, tinyTree(), 0644); err != nil {
		t.Fatal(err)
	}
	if err := installRegistry(root, tree); err != nil {
		t.Fatal(err)
	}
	read := func(path string) []byte {
		t.Helper()
		b, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		return b
	}
	registry := filepath.Join(root, registryDir, registryFile)
	provider := filepath.Join(root, cameraProvider)
	bare, original := read(registry), read(profilePath)

	// Off on a root that never had the camera changes nothing.
	if err := cameraCmd([]string{"-off", root}); err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(bare, read(registry)) || !bytes.Equal(original, read(profilePath)) {
		t.Fatal("turning off a camera that was never on changed the root")
	}

	module := filepath.Join(t.TempDir(), "provider")
	caps := filepath.Join(t.TempDir(), "caps.json")
	if err := os.WriteFile(module, []byte("provider"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(caps, []byte(`{"Back Camera":{"width":4096,"height":3072}}`), 0644); err != nil {
		t.Fatal(err)
	}
	on := func() {
		t.Helper()
		if err := cameraCmd([]string{root, module, caps}); err != nil {
			t.Fatal(err)
		}
	}
	on()
	withCamera, configured := read(registry), read(profilePath)

	if err := cameraCmd([]string{"-off", root}); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(provider); !os.IsNotExist(err) {
		t.Fatalf("provider still installed: %v", err)
	}
	if !bytes.Equal(original, read(profilePath)) {
		t.Fatal("capture profile is not the firmware's again")
	}
	off := read(registry)
	for _, class := range []string{"AppleCamera", "AppleM2ScalerCSCDriver"} {
		if bytes.Contains(off, []byte(class)) {
			t.Fatalf("registry still publishes %s", class)
		}
	}
	if !bytes.Equal(bare, off) {
		t.Fatal("registry without the camera differs from one never given it")
	}
	if err := cameraCmd([]string{"-off", root}); err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(off, read(registry)) {
		t.Fatal("a second off changed the registry")
	}

	// On again: the same root as before it was turned off.
	on()
	if !bytes.Equal(withCamera, read(registry)) || !bytes.Equal(configured, read(profilePath)) {
		t.Fatal("turning the camera on again did not restore the same root")
	}
	if string(read(provider)) != "provider" {
		t.Fatal("provider not installed again")
	}
}
