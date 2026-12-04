//go:build live

package toolchain

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"os"
	"path/filepath"
	"slices"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// TestLiveVulkanExtract extracts the shaderc files from the real SDK installer.
// The work directory ends up with exactly the six files and the marker, and
// every file has the SHA-256 that 7-Zip's extraction of the same archives gave.
func TestLiveVulkanExtract(t *testing.T) {
	work, _, seedDir := liveEnv(t)
	d, err := workdir.Resolve(work)
	if err != nil {
		t.Fatal(err)
	}
	if err := d.Prepare(); err != nil {
		t.Fatal(err)
	}
	tools, err := pins.Tools()
	if err != nil {
		t.Fatal(err)
	}
	pin, err := pins.Find(tools, "vulkan-sdk")
	if err != nil {
		t.Fatal(err)
	}
	file, err := archiveName(pin)
	if err != nil {
		t.Fatal(err)
	}
	if seedDir != "" {
		if err := copyFile(filepath.Join(seedDir, file), filepath.Join(d.Downloads(), file)); err != nil {
			t.Logf("seed: %v", err)
		}
	}

	sdk, err := ProvisionVulkan(context.Background(), d, pin, ui.NewConsoleProgress(os.Stdout))
	if err != nil {
		t.Fatal(err)
	}
	want := map[string]string{
		"Lib/shaderc_combined.lib":     "d4e1e6c03df557505f3a76fd825dbb873b0101764dc9811b8d833768a56fb398",
		"Include/shaderc/env.h":        "645d5d8c0bbc874e42be727d8bb3cb887408b39a7335e99f33bf1f923142dac8",
		"Include/shaderc/shaderc.h":    "78a8195db6fa67b94e95014fe08f63063c36d2b581d182bae0f7cd4e86d59588",
		"Include/shaderc/shaderc.hpp":  "1230c3d7e07bf431555b820ff957b46f7f3e3609ba0839d8c85ed09f809a6405",
		"Include/shaderc/status.h":     "c379f95263f2a319de6805a68749b5bdf78ec885075bc504d6d2c1173c032941",
		"Include/shaderc/visibility.h": "9bb1c9db00ab812ced4b22bb813a8950ecb7c9cdf7a92135db0c71f0804b3d62",
	}
	files := listFiles(t, sdk)
	if len(files) != len(want)+1 || !slices.Contains(files, ".verified-sha256") {
		t.Errorf("files = %v, want the six files and the marker", files)
	}
	for rel, sum := range want {
		b, err := os.ReadFile(filepath.Join(sdk, filepath.FromSlash(rel)))
		if err != nil {
			t.Error(err)
			continue
		}
		got := sha256.Sum256(b)
		if hex.EncodeToString(got[:]) != sum {
			t.Errorf("%s: SHA-256 %x, want %s", rel, got, sum)
		}
		t.Logf("%s %d bytes %x", rel, len(b), got)
	}
}
