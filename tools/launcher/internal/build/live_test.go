//go:build live

package build

import (
	"context"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/source"
	"tox2-recomp/tools/launcher/internal/toolchain"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// copyFile copies src to dst, creating the directory of dst.
func copyFile(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	if err := os.MkdirAll(filepath.Dir(dst), 0o777); err != nil {
		return err
	}
	out, err := os.Create(dst)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		out.Close()
		return err
	}
	return out.Close()
}

// TestLiveRepoDeps checks out the head commit of TOX2_LAUNCHER_LIVE_REPO into
// the work directory and fetches the FFmpeg build and the GameInput package it
// pins from their real URLs. Without TOX2_LAUNCHER_LIVE_SEED both archives are
// downloaded, which shows that the pinned URLs still answer.
func TestLiveRepoDeps(t *testing.T) {
	work := os.Getenv("TOX2_LAUNCHER_LIVE_WORK")
	repo := os.Getenv("TOX2_LAUNCHER_LIVE_REPO")
	if work == "" || repo == "" {
		t.Skip("TOX2_LAUNCHER_LIVE_WORK and TOX2_LAUNCHER_LIVE_REPO are not set")
	}
	ctx := context.Background()
	p := ui.NewConsoleProgress(os.Stdout)
	d, err := workdir.Resolve(work)
	if err != nil {
		t.Fatal(err)
	}
	if err := d.Prepare(); err != nil {
		t.Fatal(err)
	}
	seedDir := os.Getenv("TOX2_LAUNCHER_LIVE_SEED")
	seed := func(file string) {
		if seedDir == "" {
			return
		}
		if err := copyFile(filepath.Join(seedDir, file), filepath.Join(d.Downloads(), file)); err != nil {
			t.Logf("seed: %v", err)
		}
	}

	tools, err := pins.Tools()
	if err != nil {
		t.Fatal(err)
	}
	mingit, err := pins.Find(tools, "mingit")
	if err != nil {
		t.Fatal(err)
	}
	seed(filepath.Base(mingit.URL))
	if err := toolchain.Provision(ctx, d, tools, []string{"mingit"}, p); err != nil {
		t.Fatal(err)
	}
	// The commit is the head of the repository, as the launcher's own build
	// would pin it. Any git does for this one query.
	out, err := exec.Command("git", "-C", repo, "rev-parse", "HEAD").Output()
	if err != nil {
		t.Fatal(err)
	}
	commit := strings.TrimSpace(string(out))
	paths := toolchain.Paths(d)
	if err := source.Checkout(ctx, paths.Git, repo, commit, d.Src(), toolchain.ChildEnv(d, paths, nil)); err != nil {
		t.Fatal(err)
	}

	ff, err := readFFmpegPin(d.Src())
	if err != nil {
		t.Fatal(err)
	}
	gi, err := readGameInputPin(d.Src())
	if err != nil {
		t.Fatal(err)
	}
	seed(ff.Asset)
	seed("microsoft.gameinput." + gi.Version + ".nupkg")

	msi, err := FetchRepoDeps(ctx, d.Src(), d, p)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(msi); err != nil {
		t.Error(err)
	}
	ffDir := filepath.Join(d.Src(), "generated", "deps", "ffmpeg", strings.TrimSuffix(ff.Asset, ".zip"))
	giDir := filepath.Join(d.Src(), "generated", "deps", "gameinput", gi.Version)
	if !fetch.MarkerMatches(ffDir, ff.SHA256) {
		t.Errorf("no FFmpeg marker in %s", ffDir)
	}
	if !fetch.MarkerMatches(giDir, gi.SHA256) {
		t.Errorf("no GameInput marker in %s", giDir)
	}
	for _, stem := range []string{"avutil", "swresample", "swscale", "avcodec"} {
		// Media.cmake expects exactly one DLL per name.
		if m, _ := filepath.Glob(filepath.Join(ffDir, "bin", stem+"-*.dll")); len(m) != 1 {
			t.Errorf("%s DLLs in %s/bin: %v", stem, ffDir, m)
		}
	}
	t.Logf("FFmpeg tree: %s", ffDir)
	t.Logf("GameInput msi: %s", msi)
}
