//go:build live

package source

import (
	"context"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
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

// TestLiveCheckoutRepo checks out the head commit of TOX2_LAUNCHER_LIVE_REPO
// with the provisioned MinGit and the launcher's child environment. The
// submodules come from the URLs in the repository's .gitmodules, so this test
// needs the network.
func TestLiveCheckoutRepo(t *testing.T) {
	work := os.Getenv("TOX2_LAUNCHER_LIVE_WORK")
	repo := os.Getenv("TOX2_LAUNCHER_LIVE_REPO")
	if work == "" || repo == "" {
		t.Skip("TOX2_LAUNCHER_LIVE_WORK and TOX2_LAUNCHER_LIVE_REPO are not set")
	}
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
	mingit, err := pins.Find(tools, "mingit")
	if err != nil {
		t.Fatal(err)
	}
	if seedDir := os.Getenv("TOX2_LAUNCHER_LIVE_SEED"); seedDir != "" {
		file := filepath.Base(mingit.URL)
		if err := copyFile(filepath.Join(seedDir, file), filepath.Join(d.Downloads(), file)); err != nil {
			t.Logf("seed: %v", err)
		}
	}
	if err := toolchain.Provision(context.Background(), d, tools, []string{"mingit"}, ui.NewConsoleProgress(os.Stdout)); err != nil {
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
	env := toolchain.ChildEnv(d, paths, nil)
	if err := Checkout(context.Background(), paths.Git, repo, commit, d.Src(), env); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(d.Src(), "externals", "imgui", "LICENSE.txt")); err != nil {
		t.Errorf("submodule file: %v", err)
	}
	targets, err := pins.LoadTargets()
	if err != nil {
		t.Fatal(err)
	}
	if err := CheckTargets(d.Src(), targets); err != nil {
		t.Errorf("CheckTargets: %v", err)
	}

	// A second call keeps the checkout and needs no network.
	if err := Checkout(context.Background(), paths.Git, repo, commit, d.Src(), env); err != nil {
		t.Errorf("re-run: %v", err)
	}
}
