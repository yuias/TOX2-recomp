//go:build live

package toolchain

import (
	"context"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// liveEnv returns the work directory, repository and optional seed directory of
// the live tests, or skips the test when the first two are not set.
func liveEnv(t *testing.T) (work, repo, seedDir string) {
	t.Helper()
	work = os.Getenv("TOX2_LAUNCHER_LIVE_WORK")
	repo = os.Getenv("TOX2_LAUNCHER_LIVE_REPO")
	if work == "" || repo == "" {
		t.Skip("TOX2_LAUNCHER_LIVE_WORK and TOX2_LAUNCHER_LIVE_REPO are not set")
	}
	return work, repo, os.Getenv("TOX2_LAUNCHER_LIVE_SEED")
}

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

// runTool starts exe by absolute path with the child environment and returns
// its output and error.
func runTool(t *testing.T, dir string, env []string, exe string, args ...string) (string, error) {
	t.Helper()
	cmd := exec.Command(exe, args...)
	cmd.Dir = dir
	cmd.Env = env
	out, err := cmd.CombinedOutput()
	t.Logf("%s %s\n%s", filepath.Base(exe), strings.Join(args, " "), out)
	return string(out), err
}

func TestLiveProvision(t *testing.T) {
	work, repo, seedDir := liveEnv(t)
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
	names := []string{"mingit", "llvm", "cmake", "ninja", "python"}

	if seedDir != "" {
		for _, name := range names {
			tool, err := pins.Find(tools, name)
			if err != nil {
				t.Fatal(err)
			}
			file, err := archiveName(tool)
			if err != nil {
				t.Fatal(err)
			}
			if err := copyFile(filepath.Join(seedDir, file), filepath.Join(d.Downloads(), file)); err != nil {
				t.Logf("seed: %v", err)
			}
		}
	}
	if err := Provision(context.Background(), d, tools, names, ui.NewConsoleProgress(os.Stdout)); err != nil {
		t.Fatal(err)
	}

	// The python checks import ps3recomp from <work>/src/tools, the third entry
	// of python314._pth. The real checkout is made by a later step, so the
	// repository's tools directory stands in for it.
	srcTools := filepath.Join(d.Src(), "tools")
	err = filepath.WalkDir(filepath.Join(repo, "tools"), func(path string, e fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if e.IsDir() && (e.Name() == "launcher" || e.Name() == "__pycache__") {
			return filepath.SkipDir
		}
		if e.IsDir() {
			return nil
		}
		rel, err := filepath.Rel(filepath.Join(repo, "tools"), path)
		if err != nil {
			return err
		}
		return copyFile(path, filepath.Join(srcTools, rel))
	})
	if err != nil {
		t.Fatal(err)
	}

	paths := Paths(d)
	env := ChildEnv(d, paths, nil)
	checks := []struct {
		exe  string
		args []string
		want string
	}{
		{paths.Clang, []string{"--version"}, "23.1.6"},
		{paths.CMake, []string{"--version"}, "4.4.4"},
		{paths.Ninja, []string{"--version"}, "1.13.2"},
		{paths.Git, []string{"--version"}, "2.56.1"},
		{paths.Python, []string{"-c", "import sys;print(sys.version)"}, "3.14.10"},
		{paths.Python, []string{"-B", "tools/ps3tool.py", "emit", "--help"}, ""},
	}
	for _, c := range checks {
		out, err := runTool(t, d.Src(), env, c.exe, c.args...)
		if err != nil {
			t.Errorf("%s %v: %v", filepath.Base(c.exe), c.args, err)
		}
		if !strings.Contains(out, c.want) {
			t.Errorf("%s %v: output does not contain %q", filepath.Base(c.exe), c.args, c.want)
		}
	}

	out, err := runTool(t, d.Src(), env, paths.Python, "-c", "import sys;print(sys.path)")
	if err != nil {
		t.Fatal(err)
	}
	entries := regexp.MustCompile(`'([^']*)'`).FindAllStringSubmatch(out, -1)
	if len(entries) == 0 {
		t.Fatalf("no sys.path entries in %q", out)
	}
	root := strings.ToLower(d.Root) + string(filepath.Separator)
	for _, m := range entries {
		entry := strings.ToLower(filepath.Clean(strings.ReplaceAll(m[1], `\`, `\`)))
		if !strings.HasPrefix(entry+string(filepath.Separator), root) {
			t.Errorf("sys.path entry %q is outside the work directory", m[1])
		}
	}
}
