//go:build live

package output

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"tox2-recomp/tools/launcher/internal/toolchain"
	"tox2-recomp/tools/launcher/internal/ui"
)

// TestLivePlaceScratchBuild places the output of a finished build into a
// stand-in game folder and runs the real import check against System32. The
// work directory TOX2_LAUNCHER_LIVE_WORK must hold src/ with build/release/bin
// and generated/inputs. The C++ runtime DLLs come from the installed Visual
// Studio, as on the launcher's VS path. The save data directory is a scratch
// directory, never the player's %LOCALAPPDATA%.
//
// With TOX2_LAUNCHER_LIVE_SFO (a PARAM.SFO of the game) it also starts the
// placed exe with --load-only from an empty working directory.
func TestLivePlaceScratchBuild(t *testing.T) {
	work := os.Getenv("TOX2_LAUNCHER_LIVE_WORK")
	if work == "" || os.Getenv("TOX2_LAUNCHER_LIVE_REPO") == "" {
		t.Skip("TOX2_LAUNCHER_LIVE_WORK and TOX2_LAUNCHER_LIVE_REPO are not set")
	}
	msvc, err := toolchain.DetectVS(23)
	if err != nil {
		t.Fatal(err)
	}
	if msvc == nil {
		t.Skip("no suitable Visual Studio for the C++ runtime DLLs")
	}

	scratch := t.TempDir()
	gameDir := filepath.Join(scratch, "ゲーム dir")
	hddDir := filepath.Join(scratch, "hdd")
	if sfo := os.Getenv("TOX2_LAUNCHER_LIVE_SFO"); sfo != "" {
		data, err := os.ReadFile(sfo)
		if err != nil {
			t.Fatal(err)
		}
		writeFile(t, filepath.Join(gameDir, "PS3_GAME", "PARAM.SFO"), string(data))
		writeFile(t, filepath.Join(gameDir, "PS3_GAME", "USRDIR", ".keep"), "")
	}
	if err := os.MkdirAll(gameDir, 0o777); err != nil {
		t.Fatal(err)
	}

	p := ui.NewConsoleProgress(os.Stdout)
	src := filepath.Join(work, "src")
	for round := 1; round <= 2; round++ {
		warnings, err := Place(src, gameDir, "", hddDir, msvc.CRTDLLs, p)
		if err != nil {
			t.Fatalf("round %d: %v", round, err)
		}
		t.Logf("round %d warnings: %v", round, warnings)
	}
	bin := filepath.Join(gameDir, "tox2", "bin")
	t.Logf("placed: %v", listTree(t, filepath.Join(gameDir, "tox2")))

	if os.Getenv("TOX2_LAUNCHER_LIVE_SFO") == "" {
		return
	}
	cwd := t.TempDir()
	cmd := exec.Command(filepath.Join(bin, "tox2_game.exe"), "--load-only")
	cmd.Dir = cwd
	out, err := cmd.CombinedOutput()
	t.Logf("--load-only output:\n%s", out)
	if err != nil {
		t.Fatalf("--load-only: %v", err)
	}
	for _, dir := range []string{"dev_hdd0", "dev_hdd1"} {
		if _, err := os.Stat(filepath.Join(hddDir, dir)); err != nil {
			t.Errorf("the game did not create %s: %v", dir, err)
		}
	}
}
