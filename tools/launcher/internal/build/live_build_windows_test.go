//go:build live

package build

import (
	"bufio"
	"bytes"
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/source"
	"tox2-recomp/tools/launcher/internal/toolchain"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// clangMajor is the major version of the pinned LLVM.
const clangMajor = 23

// liveInput returns the path of a game input for the live tests: the value of
// the environment variable, else the path that the repository's own build tree
// holds in its CMake cache (build/release/CMakeCache.txt), which is where the
// developer's EBOOT.BIN and PUP are known to be.
func liveInput(t *testing.T, repo, envName, cacheVar string) string {
	t.Helper()
	if v := os.Getenv(envName); v != "" {
		return v
	}
	f, err := os.Open(filepath.Join(repo, "build", "release", "CMakeCache.txt"))
	if err != nil {
		t.Fatalf("set %s: %v", envName, err)
	}
	defer f.Close()
	re := regexp.MustCompile(`^` + cacheVar + `:[A-Z]+=(.+)$`)
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		if m := re.FindStringSubmatch(strings.TrimSpace(sc.Text())); m != nil {
			return filepath.FromSlash(m[1])
		}
	}
	t.Fatalf("set %s: %s is not in the CMake cache of the repository", envName, cacheVar)
	return ""
}

// liveConfig provisions everything the build needs in the work directory of the
// live tests, the way the launcher does before it builds, and returns the
// configuration, the state and the log. Visual Studio is used when it is
// found; TOX2_LAUNCHER_LIVE_XWIN=1 takes the xwin path instead.
func liveConfig(t *testing.T) (Config, *workdir.State, *os.File, ui.Progress) {
	t.Helper()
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
	for _, tool := range tools {
		seed(filepath.Base(tool.URL))
	}

	if err := toolchain.Provision(ctx, d, tools, []string{"mingit"}, p); err != nil {
		t.Fatal(err)
	}
	out, err := exec.Command("git", "-C", repo, "rev-parse", "HEAD").Output()
	if err != nil {
		t.Fatal(err)
	}
	commit := strings.TrimSpace(string(out))
	paths := toolchain.Paths(d)
	if err := source.Checkout(ctx, paths.Git, repo, commit, d.Src(), toolchain.ChildEnv(d, paths, nil)); err != nil {
		t.Fatal(err)
	}
	target, err := pins.LoadTarget()
	if err != nil {
		t.Fatal(err)
	}
	if err := source.CheckTarget(d.Src(), target); err != nil {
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
	if _, err := FetchRepoDeps(ctx, d.Src(), d, p); err != nil {
		t.Fatal(err)
	}

	if err := toolchain.Provision(ctx, d, tools, []string{"llvm", "cmake", "ninja", "python"}, p); err != nil {
		t.Fatal(err)
	}
	vulkan, err := pins.Find(tools, "vulkan-sdk")
	if err != nil {
		t.Fatal(err)
	}
	sdk, err := toolchain.ProvisionVulkan(ctx, d, vulkan, p)
	if err != nil {
		t.Fatal(err)
	}
	var msvc *toolchain.MSVC
	if os.Getenv("TOX2_LAUNCHER_LIVE_XWIN") == "" {
		if msvc, err = toolchain.DetectVS(clangMajor); err != nil {
			t.Fatal(err)
		}
	}
	if msvc == nil {
		if msvc, err = toolchain.ProvisionXwin(ctx, d, tools, p); err != nil {
			t.Fatal(err)
		}
	}
	t.Logf("toolchain: %s", msvc.Kind)

	eboot := liveInput(t, repo, "TOX2_LAUNCHER_LIVE_EBOOT", "TOX2_EBOOT_BIN")
	pup := liveInput(t, repo, "TOX2_LAUNCHER_LIVE_PUP", "TOX2_PUP")
	if err := d.CopyInputs(workdir.OpenFile(eboot), pup, target, p); err != nil {
		t.Fatal(err)
	}
	state, err := d.LoadState(commit, target.EbootBin.SHA256)
	if err != nil {
		t.Fatal(err)
	}
	log, err := os.OpenFile(d.LogFile(), os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o666)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { log.Close() })

	cfg := Config{
		Work:      d,
		Src:       d.Src(),
		Tools:     paths,
		MSVC:      msvc,
		VulkanSDK: sdk,
		Jobs:      machineJobs(t),
	}
	cfg.Env = Environment(cfg)
	return cfg, state, log, p
}

// machineJobs is the launcher's own choice of --jobs on this machine.
func machineJobs(t *testing.T) int {
	t.Helper()
	ram, err := PhysicalMemory()
	if err != nil {
		t.Fatal(err)
	}
	return DefaultJobs(runtime.NumCPU(), ram)
}

// logHas reports whether the log file holds text.
func logHas(t *testing.T, path, text string) bool {
	t.Helper()
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return bytes.Contains(b, []byte(text))
}

// TestLiveDecryptSteps runs the first two commands of the plan (configure and
// tox2_inputs) in the work directory: it decrypts EBOOT.BIN and the PUP. Run it with its own TOX2_LAUNCHER_LIVE_WORK: in a work
// directory where the steps are already recorded, they are skipped.
func TestLiveDecryptSteps(t *testing.T) {
	cfg, state, log, p := liveConfig(t)
	if err := Run(context.Background(), Plan(cfg)[:2], cfg.Env, state, log, p); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(cfg.Src, "generated", "inputs", "EBOOT.elf")); err != nil {
		t.Error(err)
	}
	if !logHas(t, cfg.Work.LogFile(), "matches the pin") {
		t.Error(`the log has no line "matches the pin"`)
	}
}

// TestLiveBuildGame runs the whole plan: the three code generators and the
// Release build of tox2_game. It occupies the machine for the whole build (about
// 950 CPU seconds), so tell the user before running it.
func TestLiveBuildGame(t *testing.T) {
	cfg, state, log, p := liveConfig(t)
	t.Logf("jobs: %d", cfg.Jobs)
	if err := Run(context.Background(), Plan(cfg), cfg.Env, state, log, p); err != nil {
		t.Fatal(err)
	}
	// Every output that Run checks before it skips a step must exist.
	for _, c := range Plan(cfg) {
		for _, rel := range steps[c.ID].outputs {
			info, err := os.Stat(filepath.Join(c.Dir, filepath.FromSlash(rel)))
			if err != nil {
				t.Errorf("step %s: %v", c.ID, err)
				continue
			}
			t.Logf("step %s: %s, %d bytes", c.ID, rel, info.Size())
		}
	}
	if !logHas(t, cfg.Work.LogFile(), "matches the pin") {
		t.Error(`the log has no line "matches the pin"`)
	}
}
