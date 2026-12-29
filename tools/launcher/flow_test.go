package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/build"
	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/sysdeps"
	"tox2-recomp/tools/launcher/internal/toolchain"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/validate"
	"tox2-recomp/tools/launcher/internal/workdir"
)

const testRef = "0123456789abcdef0123456789abcdef01234567"

// harness is a flow whose steps are fakes that record their calls. The work
// directory, the lock, the state and the copies of the inputs are the real ones.
type harness struct {
	t       *testing.T
	f       *flow
	calls   []string
	out     bytes.Buffer
	errOut  bytes.Buffer
	work    string
	gameDir string

	// Behaviour of the fakes.
	problems         []validate.Problem
	consent          bool
	noVS             bool
	gameInput        sysdeps.GameInputStatus
	gameInputAfter   *sysdeps.GameInputStatus // the status after an install, when it differs
	installErr       error
	installReboot    bool
	provisionErr     error
	buildErr         error
	onBuild          func(s *workdir.State) error
	detectedAfterRun bool
}

func sum(b []byte) string {
	h := sha256.Sum256(b)
	return hex.EncodeToString(h[:])
}

func newHarness(t *testing.T) *harness {
	t.Helper()
	tmp := t.TempDir()
	h := &harness{t: t, consent: true, work: filepath.Join(tmp, "w"), gameDir: filepath.Join(tmp, "game")}

	eboot, pup := []byte("eboot"), []byte("pup")
	write := func(path string, data []byte) {
		if err := os.MkdirAll(filepath.Dir(path), 0o777); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, data, 0o666); err != nil {
			t.Fatal(err)
		}
	}
	write(filepath.Join(h.gameDir, "PS3_GAME", "USRDIR", "EBOOT.BIN"), eboot)
	pupPath := filepath.Join(tmp, "PS3UPDAT.PUP")
	write(pupPath, pup)

	var tools []pins.Tool
	for _, name := range toolNames(true) {
		tools = append(tools, pins.Tool{Name: name, Version: "1.0", Size: 3 << 20})
	}
	tools[1].Version = "23.1.6" // llvm

	rec := func(name string) { h.calls = append(h.calls, name) }
	s := &steps{
		resolvePaths: ui.ResolvePaths,
		interactive:  func() bool { return false },
		hddDir:       func() (string, error) { return filepath.Join(tmp, "hdd"), nil },
		check: func(_, _, _ string, targets []pins.Target, _ ui.Progress) (pins.Target, []validate.Problem) {
			rec("check")
			return targets[0], h.problems
		},
		resolveWork: func(string) (workdir.Dir, error) {
			rec("resolveWork")
			return workdir.Dir{Root: h.work}, nil
		},
		checkSpace: func(workdir.Dir, string) error { rec("checkSpace"); return nil },
		confirm:    func(string) (bool, error) { rec("confirm"); return h.consent, nil },
		elevated:   func() bool { return false },
		detectVS: func(major int) (*toolchain.MSVC, error) {
			rec("detectVS")
			if major != 23 {
				t.Errorf("detectVS got clang major %d, want 23", major)
			}
			if h.noVS {
				return nil, nil
			}
			return &toolchain.MSVC{Kind: "vs", CRTDLLs: []string{"vcruntime140.dll"}}, nil
		},
		provision: func(_ context.Context, _ workdir.Dir, _ []pins.Tool, names []string, _ ui.Progress) error {
			rec("provision:" + strings.Join(names, ","))
			return h.provisionErr
		},
		provisionXwin: func(context.Context, workdir.Dir, []pins.Tool, ui.Progress) (*toolchain.MSVC, error) {
			rec("xwin")
			return &toolchain.MSVC{Kind: "xwin", CRTDLLs: []string{"vcruntime140.dll"}}, nil
		},
		provisionVulkan: func(context.Context, workdir.Dir, pins.Tool, ui.Progress) (string, error) {
			rec("vulkan")
			return filepath.Join(h.work, "vulkan"), nil
		},
		xwinLicenseURL: "https://example.invalid/xwin-licence",
		checkout:       func(context.Context, string, string, string, string, []string) error { rec("checkout"); return nil },
		checkTargets:   func(string, []pins.Target) error { rec("checkTargets"); return nil },
		fetchRepoDeps: func(context.Context, string, workdir.Dir, ui.Progress) (string, error) {
			rec("fetchRepoDeps")
			return "GameInputRedist.msi", nil
		},
		detectGameInput: func(string) (sysdeps.GameInputStatus, error) {
			rec("detectGameInput")
			if h.detectedAfterRun && h.gameInputAfter != nil {
				return *h.gameInputAfter, nil
			}
			return h.gameInput, nil
		},
		installGameInput: func(string) (bool, error) {
			rec("installGameInput")
			h.detectedAfterRun = true
			return h.installReboot, h.installErr
		},
		defaultJobs: func() (int, error) { return 4, nil },
		runBuild: func(_ context.Context, cmds []build.Command, env []string, st *workdir.State, log io.Writer, _ ui.Progress) error {
			rec("build")
			if len(cmds) == 0 || len(env) == 0 {
				t.Errorf("runBuild got %d commands and %d environment entries", len(cmds), len(env))
			}
			if _, ok := log.(*os.File); !ok {
				t.Errorf("the build log is %T, want *os.File so errors can name it", log)
			}
			if h.onBuild != nil {
				return h.onBuild(st)
			}
			return h.buildErr
		},
		place: func(string, string, string, []string, ui.Progress) ([]string, error) {
			rec("place")
			return nil, nil
		},
	}

	h.f = &flow{
		o:       options{gameDir: h.gameDir, pup: pupPath, noDialogs: true},
		repo:    "example-repo",
		ref:     testRef,
		targets: []pins.Target{{TitleID: "BLUS31397", Title: "Test (North America)", EbootBin: pins.FilePin{Size: int64(len(eboot)), SHA256: sum(eboot)}, Pup: pins.FilePin{Size: int64(len(pup)), SHA256: sum(pup)}}},
		tools:   tools,
		s:       s,
		out:     &h.out,
		errOut:  &h.errOut,
		p:       ui.NewConsoleProgress(&h.out),

		launcherCommit: "fedcba9876543210fedcba9876543210fedcba98",
	}
	return h
}

func (h *harness) run() int { return h.runCtx(context.Background()) }

func (h *harness) runCtx(ctx context.Context) int {
	h.t.Helper()
	code := h.f.run(ctx)
	h.t.Logf("exit %d\nstdout:\n%s\nstderr:\n%s", code, h.out.String(), h.errOut.String())
	return code
}

// again prepares a second run of the same inputs: a new flow and empty
// buffers and call list.
func (h *harness) again() {
	nf := *h.f
	nf.work, nf.logPath, nf.warnings, nf.reboot = nil, "", nil, false
	h.f = &nf
	h.calls = nil
	h.out.Reset()
	h.errOut.Reset()
	h.detectedAfterRun = false
}

func (h *harness) exists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

func (h *harness) index(call string) int { return slices.Index(h.calls, call) }

func TestFlowOrder(t *testing.T) {
	h := newHarness(t)
	h.gameInput = sysdeps.GameInputStatus{Installed: true, Version: "4.1.315.0"}
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	want := []string{
		"check", "resolveWork", "checkSpace", "detectVS", "confirm",
		"provision:mingit", "checkout", "checkTargets", "fetchRepoDeps", "detectGameInput",
		"provision:llvm,cmake,ninja,python", "vulkan", "build", "place",
	}
	if !slices.Equal(h.calls, want) {
		t.Errorf("calls:\n%v\nwant:\n%v", h.calls, want)
	}
	if strings.Contains(h.out.String(), "Microsoft C++ runtime") {
		t.Error("the Visual Studio path asks for the Microsoft licence")
	}
	if !strings.Contains(h.out.String(), "The disc is Test (North America), BLUS31397.") {
		t.Error("the detected release is not shown")
	}
	if !strings.Contains(h.out.String(), "LunarG") {
		t.Error("the consent does not name the LunarG terms")
	}
}

func TestFlowOrderXwin(t *testing.T) {
	h := newHarness(t)
	h.noVS = true
	h.gameInput = sysdeps.GameInputStatus{Installed: true}
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	if h.index("xwin") < h.index("vulkan") || h.index("xwin") > h.index("build") {
		t.Errorf("xwin must come after the other tools and before the build: %v", h.calls)
	}
	out := h.out.String()
	if !strings.Contains(out, "Microsoft C++ runtime") || !strings.Contains(out, "https://example.invalid/xwin-licence") {
		t.Errorf("the consent does not name the Microsoft licence:\n%s", out)
	}
}

func TestForceXwinSkipsVSDetection(t *testing.T) {
	h := newHarness(t)
	h.f.o.forceXwin = true
	h.gameInput = sysdeps.GameInputStatus{Installed: true}
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	if h.index("detectVS") >= 0 {
		t.Error("--force-xwin called detectVS")
	}
	if h.index("xwin") < 0 {
		t.Error("--force-xwin did not provision xwin")
	}
}

func TestValidationBeforeAnyDownload(t *testing.T) {
	h := newHarness(t)
	h.problems = []validate.Problem{{Path: "PARAM.SFO", Message: "The disc is BLUS00000."}}
	if code := h.run(); code != exitInputRefuse {
		t.Fatalf("exit code %d, want 3", code)
	}
	if !slices.Equal(h.calls, []string{"check"}) {
		t.Errorf("calls after a refused input: %v", h.calls)
	}
	if !strings.Contains(h.errOut.String(), "The disc is BLUS00000.") {
		t.Errorf("the problem is not shown:\n%s", h.errOut.String())
	}
	if h.exists(h.work) {
		t.Error("the work directory was created for refused inputs")
	}
}

func TestConsentBeforeDownload(t *testing.T) {
	h := newHarness(t)
	h.consent = false
	if code := h.run(); code != exitFailure {
		t.Fatalf("exit code %d, want 1", code)
	}
	for _, c := range h.calls {
		if strings.HasPrefix(c, "provision") || c == "checkout" || c == "vulkan" || c == "xwin" || c == "fetchRepoDeps" {
			t.Errorf("%s ran after the consent was declined", c)
		}
	}
	if h.index("confirm") < 0 {
		t.Error("the consent was not asked")
	}
}

func TestAcceptLicensesSkipsPrompt(t *testing.T) {
	h := newHarness(t)
	h.f.o.acceptLicenses = true
	h.gameInput = sysdeps.GameInputStatus{Installed: true}
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	if h.index("confirm") >= 0 {
		t.Error("--accept-licenses still asked")
	}
}

func TestGameInputAfterRepoDepsBeforeBuild(t *testing.T) {
	h := newHarness(t)
	h.gameInput = sysdeps.GameInputStatus{Installed: true}
	h.run()
	deps, detect, first := h.index("fetchRepoDeps"), h.index("detectGameInput"), h.index("build")
	if deps < 0 || detect < 0 || first < 0 || !(deps < detect && detect < first) {
		t.Errorf("want fetchRepoDeps < detectGameInput < build, got %v", h.calls)
	}
}

func TestSkipGameInput(t *testing.T) {
	h := newHarness(t)
	h.f.o.skipGameInput = true
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	if h.index("detectGameInput") >= 0 || h.index("installGameInput") >= 0 {
		t.Errorf("--skip-gameinput still touched the runtime: %v", h.calls)
	}
}

func TestDeclinedUACIsWarning(t *testing.T) {
	h := newHarness(t)
	h.installErr = fmt.Errorf("start msiexec: %w", sysdeps.ErrDeclined)
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	if h.index("build") < 0 || h.index("place") < 0 {
		t.Errorf("the run stopped after the declined prompt: %v", h.calls)
	}
	out := h.out.String()
	if !strings.Contains(out, "Administrator rights are needed to install the GameInput runtime. A UAC prompt follows.") {
		t.Errorf("no notice before the prompt:\n%s", out)
	}
	if got := strings.Count(out, "Gamepads stay disabled"); got != 2 {
		t.Errorf("the warning appears %d times (when it happens and in the summary), want 2", got)
	}
}

func TestGameInputInstalledNeedsReboot(t *testing.T) {
	h := newHarness(t)
	h.installReboot = true
	h.gameInputAfter = &sysdeps.GameInputStatus{Installed: true, Version: "4.1.315.0"}
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	if n := strings.Count(strings.Join(h.calls, " "), "detectGameInput"); n != 2 {
		t.Errorf("detection ran %d times, want 2 (before and after the install)", n)
	}
	if !strings.Contains(h.out.String(), "Restarting Windows is recommended") {
		t.Errorf("no reboot note:\n%s", h.out.String())
	}
	if strings.Contains(h.out.String(), "warning:") {
		t.Errorf("a successful install produced a warning:\n%s", h.out.String())
	}
}

func TestGameInputStillMissingAfterInstallIsWarning(t *testing.T) {
	h := newHarness(t)
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	if !strings.Contains(h.out.String(), "still not registered") {
		t.Errorf("no warning for a missing runtime after the install:\n%s", h.out.String())
	}
}

// The messages below are built from the two formats of fetch.Download.
func TestOutdatedMessage(t *testing.T) {
	const url = "https://example.invalid/files/tool.zip"
	errs := map[string]error{
		"changed": fmt.Errorf("download llvm: %s does not match its pinned size or SHA-256: %w", url, fetch.ErrOutdated),
		"gone":    fmt.Errorf("download llvm: %s is no longer available (HTTP 404): %w", url, fetch.ErrOutdated),
		// build.FetchRepoDeps prefixes the label of the tree.
		"ffmpeg": fmt.Errorf("FFmpeg: %s is no longer available (HTTP 404): %w", url, fetch.ErrOutdated),
		// A wrapper that puts punctuation right after the URL.
		"colon": fmt.Errorf("download %s: %w", url, fetch.ErrOutdated),
	}
	for name, err := range errs {
		t.Run(name, func(t *testing.T) {
			h := newHarness(t)
			h.provisionErr = err
			h.f.releasesURL = releasesURL("https://example.invalid/owner/repo.git", "")
			if code := h.run(); code != exitFailure {
				t.Fatalf("exit code %d, want 1", code)
			}
			want := "This launcher release is out of date: " + url + " is no longer available or has changed. " +
				"Get the newest launcher from https://example.invalid/owner/repo/releases.\n"
			if got := h.errOut.String(); got != want {
				t.Errorf("message:\n%q\nwant:\n%q", got, want)
			}
		})
	}
}

func TestOutdatedMessageForLocalSource(t *testing.T) {
	h := newHarness(t)
	h.provisionErr = fmt.Errorf("download llvm: https://example.invalid/a is no longer available (HTTP 410): %w", fetch.ErrOutdated)
	h.f.releasesURL = releasesURL("https://example.invalid/owner/repo.git", "some/local/path")
	h.run()
	want := "This launcher release is out of date: https://example.invalid/a is no longer available or has changed. " +
		"Get the newest launcher release.\n"
	if got := h.errOut.String(); got != want {
		t.Errorf("message:\n%q\nwant:\n%q", got, want)
	}
}

func TestOutdatedMessageWithoutURL(t *testing.T) {
	h := newHarness(t)
	h.provisionErr = fetch.ErrOutdated
	h.run()
	if got := h.errOut.String(); !strings.HasPrefix(got, "This launcher release is out of date: a pinned download") {
		t.Errorf("message: %q", got)
	}
}

func TestReleasesURL(t *testing.T) {
	cases := []struct{ injected, override, want string }{
		{"https://example.invalid/o/r.git", "", "https://example.invalid/o/r/releases"},
		{"https://example.invalid/o/r", "", "https://example.invalid/o/r/releases"},
		{"https://example.invalid/o/r.git", "local", ""},
		{"", "", ""},
	}
	for _, c := range cases {
		if got := releasesURL(c.injected, c.override); got != c.want {
			t.Errorf("releasesURL(%q, %q) = %q, want %q", c.injected, c.override, got, c.want)
		}
	}
}

func TestResumeAfterInterrupt(t *testing.T) {
	h := newHarness(t)
	h.gameInput = sysdeps.GameInputStatus{Installed: true}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	h.onBuild = func(s *workdir.State) error {
		if err := s.MarkDone("build:configure"); err != nil {
			t.Error(err)
		}
		cancel()
		return ctx.Err()
	}
	if code := h.runCtx(ctx); code != exitInterrupted {
		t.Fatalf("exit code %d, want 130", code)
	}
	if !h.exists(filepath.Join(h.work, "state.json")) {
		t.Error("the state was not kept")
	}
	if h.exists(filepath.Join(h.work, "launcher.lock")) {
		t.Error("the lock was not released")
	}

	h.again()
	h.onBuild = func(s *workdir.State) error {
		if !s.Done("build:configure") {
			t.Error("the second run does not know the step the first one finished")
		}
		return nil
	}
	if code := h.run(); code != exitOK {
		t.Fatalf("second run: exit code %d, want 0", code)
	}
	if h.exists(h.work) {
		t.Error("the work directory is kept after the successful second run")
	}
}

func TestInterruptAtConsentPrompt(t *testing.T) {
	h := newHarness(t)
	ctx, cancel := context.WithCancel(context.Background())
	release := make(chan struct{})
	t.Cleanup(func() { close(release) })
	h.f.s.confirm = func(string) (bool, error) {
		cancel()
		<-release // a read of stdin that never returns
		return false, nil
	}
	if code := h.runCtx(ctx); code != exitInterrupted {
		t.Fatalf("exit code %d, want 130", code)
	}
}

// fetch cancels contexts of its own, for example when a transfer stalls. That
// is a failure, not an interrupt by the player.
func TestStalledDownloadIsFailure(t *testing.T) {
	h := newHarness(t)
	h.provisionErr = fmt.Errorf("download llvm: %w", context.Canceled)
	if code := h.run(); code != exitFailure {
		t.Fatalf("exit code %d, want 1", code)
	}
}

func TestWorkDirDeletedOnlyOnSuccess(t *testing.T) {
	t.Run("failure keeps it", func(t *testing.T) {
		h := newHarness(t)
		h.buildErr = errors.New("compiler crashed")
		if code := h.run(); code != exitFailure {
			t.Fatalf("exit code %d, want 1", code)
		}
		if !h.exists(h.work) {
			t.Fatal("the work directory was deleted after a failure")
		}
		if h.exists(filepath.Join(h.work, "launcher.lock")) {
			t.Error("the lock stays after a failure")
		}
		log := filepath.Join(h.work, "logs", "launcher.log")
		if !strings.Contains(h.errOut.String(), log) || !strings.Contains(h.errOut.String(), h.work) {
			t.Errorf("the message does not name the work directory and the log file:\n%s", h.errOut.String())
		}
		if h.index("place") >= 0 {
			t.Error("the game was placed after a failed build")
		}
	})
	t.Run("success deletes it", func(t *testing.T) {
		h := newHarness(t)
		if code := h.run(); code != exitOK {
			t.Fatalf("exit code %d, want 0", code)
		}
		if h.exists(h.work) {
			t.Error("the work directory is kept after a successful run")
		}
		if !strings.Contains(h.out.String(), "Done.") {
			t.Errorf("no summary:\n%s", h.out.String())
		}
	})
	t.Run("keep-work-dir keeps it", func(t *testing.T) {
		h := newHarness(t)
		h.f.o.keepWork = true
		if code := h.run(); code != exitOK {
			t.Fatalf("exit code %d, want 0", code)
		}
		if !h.exists(h.work) {
			t.Error("--keep-work-dir deleted the work directory")
		}
		if h.exists(filepath.Join(h.work, "launcher.lock")) {
			t.Error("the lock stays after the run")
		}
	})
	t.Run("placement failure keeps it", func(t *testing.T) {
		h := newHarness(t)
		h.f.s.place = func(string, string, string, []string, ui.Progress) ([]string, error) {
			return nil, errors.New("tox2_game.exe cannot be replaced")
		}
		if code := h.run(); code != exitFailure {
			t.Fatalf("exit code %d, want 1", code)
		}
		if !h.exists(h.work) {
			t.Error("the work directory was deleted although the game was not placed")
		}
	})
}

func TestUsageErrorFromPaths(t *testing.T) {
	h := newHarness(t)
	h.f.s.resolvePaths = func(string, string, bool, bool) (string, string, error) {
		return "", "", &ui.UsageError{Msg: "--game-dir is required when dialogs are not available"}
	}
	if code := h.run(); code != exitUsage {
		t.Fatalf("exit code %d, want 2", code)
	}
}

func TestCancelledDialogIsFailure(t *testing.T) {
	h := newHarness(t)
	h.f.s.resolvePaths = func(string, string, bool, bool) (string, string, error) {
		return "", "", ui.ErrCancelled
	}
	if code := h.run(); code != exitFailure {
		t.Fatalf("exit code %d, want 1", code)
	}
	if len(h.calls) != 0 {
		t.Errorf("steps ran after a cancelled dialog: %v", h.calls)
	}
}

func TestTargetMismatchNamesBothCommits(t *testing.T) {
	h := newHarness(t)
	h.f.s.checkTargets = func(string, []pins.Target) error { return errors.New("pup.size is 1, the launcher expects 2") }
	if code := h.run(); code != exitFailure {
		t.Fatalf("exit code %d, want 1", code)
	}
	for _, want := range []string{testRef, h.f.launcherCommit, "pup.size"} {
		if !strings.Contains(h.errOut.String(), want) {
			t.Errorf("the message lacks %q:\n%s", want, h.errOut.String())
		}
	}
	if h.index("fetchRepoDeps") >= 0 {
		t.Error("the flow continued after the mismatch")
	}
}

func TestElevatedStartWarns(t *testing.T) {
	h := newHarness(t)
	h.f.s.elevated = func() bool { return true }
	h.gameInput = sysdeps.GameInputStatus{Installed: true}
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
	if !strings.Contains(h.out.String(), "administrator rights") {
		t.Errorf("no warning:\n%s", h.out.String())
	}
}

func TestEnvironmentOfBuildIsNotParents(t *testing.T) {
	h := newHarness(t)
	h.gameInput = sysdeps.GameInputStatus{Installed: true}
	t.Setenv("CMAKE_GENERATOR", "Visual Studio 17 2022")
	h.f.s.runBuild = func(_ context.Context, _ []build.Command, env []string, _ *workdir.State, _ io.Writer, _ ui.Progress) error {
		for _, kv := range env {
			if strings.HasPrefix(strings.ToUpper(kv), "CMAKE_GENERATOR=") {
				t.Errorf("the build environment holds %s", kv)
			}
		}
		return nil
	}
	if code := h.run(); code != exitOK {
		t.Fatalf("exit code %d, want 0", code)
	}
}

func TestMainFlags(t *testing.T) {
	var out, errOut bytes.Buffer
	ctx := context.Background()
	if code := run(ctx, []string{"--licenses"}, &out, &errOut); code != exitOK || out.Len() == 0 {
		t.Errorf("--licenses: exit %d, output %q", code, out.String())
	}
	out.Reset()
	if code := run(ctx, []string{"--bogus"}, &out, &errOut); code != exitUsage {
		t.Errorf("--bogus: exit %d, want 2", code)
	}
	for _, ref := range []string{"abc", "-x", "0123456789abcdef0123456789abcdef0123456g"} {
		errOut.Reset()
		if code := run(ctx, []string{"--source-repo", "example-repo", "--source-ref", ref}, &out, &errOut); code != exitUsage {
			t.Errorf("--source-ref %q: exit %d, want 2 (%s)", ref, code, errOut.String())
		}
	}
	if code := run(ctx, []string{"--source-repo", "example-repo"}, &out, &errOut); code != exitUsage {
		t.Errorf("no ref: exit %d, want 2", code)
	}
}
