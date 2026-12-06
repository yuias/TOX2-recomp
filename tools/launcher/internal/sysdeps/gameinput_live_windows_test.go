//go:build live

package sysdeps

import (
	"os"
	"path/filepath"
	"testing"
)

// TestLiveDetectThisMachine runs the detection against the real Windows
// Installer database and the GameInput package of a checkout. It never calls
// InstallGameInput. The expected result holds for a machine that has
// GameInput 4.1.315.0 registered.
//
// The package comes from the checkout under TOX2_LAUNCHER_LIVE_WORK when
// build.FetchRepoDeps ran there, else from TOX2_LAUNCHER_LIVE_REPO.
func TestLiveDetectThisMachine(t *testing.T) {
	work := os.Getenv("TOX2_LAUNCHER_LIVE_WORK")
	repo := os.Getenv("TOX2_LAUNCHER_LIVE_REPO")
	if work == "" || repo == "" {
		t.Skip("TOX2_LAUNCHER_LIVE_WORK and TOX2_LAUNCHER_LIVE_REPO are not set")
	}
	var msi string
	for _, root := range []string{filepath.Join(work, "src"), repo} {
		matches, err := filepath.Glob(filepath.Join(root, "generated", "deps", "gameinput", "*", "redist", "GameInputRedist.msi"))
		if err != nil {
			t.Fatal(err)
		}
		if len(matches) > 0 {
			msi = matches[0]
			break
		}
	}
	if msi == "" {
		t.Fatal("no GameInputRedist.msi under generated/deps/gameinput in the work source or the repository")
	}
	got, err := DetectGameInput(msi)
	if err != nil {
		t.Fatal(err)
	}
	t.Logf("%s -> %+v", msi, got)
	if want := (GameInputStatus{Installed: true, Version: "4.1.315.0"}); got != want {
		t.Errorf("got %+v, want %+v", got, want)
	}
}
