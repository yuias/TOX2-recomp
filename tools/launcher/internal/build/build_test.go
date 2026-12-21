package build

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"testing"
	"time"

	"tox2-recomp/tools/launcher/internal/toolchain"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// fakeModeEnv makes the test binary act as a fake build tool: Run starts it
// with this variable set, and TestMain then runs the mode named by the last
// argument instead of the tests.
const (
	fakeModeEnv  = "BUILD_TEST_FAKE"
	fakeTraceEnv = "BUILD_TEST_TRACE"
	fakePIDEnv   = "BUILD_TEST_PIDFILE"
)

func TestMain(m *testing.M) {
	if os.Getenv(fakeModeEnv) != "" {
		fakeTool(os.Args[len(os.Args)-1])
		os.Exit(0)
	}
	os.Exit(m.Run())
}

func fakeTool(mode string) {
	switch {
	case mode == "ok":
		fmt.Println("hello")
	case mode == "fail":
		for i := range 100 {
			if i%2 == 0 {
				fmt.Printf("line %d\n", i)
			} else {
				fmt.Fprintf(os.Stderr, "line %d\n", i)
			}
		}
		// A command line of a failed edge can be far longer than any sensible buffer.
		fmt.Println("long " + strings.Repeat("x", 200000))
		os.Exit(3)
	case mode == "ninja":
		fmt.Println("[1/3] Building a.o")
		fmt.Fprintln(os.Stderr, "warning: something")
		fmt.Println("[2/3] Building b.o")
		fmt.Print("[3/3] Linking game") // no final newline
	case mode == "text":
		fmt.Println("[1/3] not ninja")
	case mode == "env":
		fmt.Println("NINJA_STATUS=" + os.Getenv("NINJA_STATUS"))
		fmt.Println("LEAK=" + os.Getenv("BUILD_TEST_LEAK"))
	case strings.HasPrefix(mode, "trace:") || strings.HasPrefix(mode, "tracefail:"):
		kind, id, _ := strings.Cut(mode, ":")
		f, err := os.OpenFile(os.Getenv(fakeTraceEnv), os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0o666)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(9)
		}
		fmt.Fprintln(f, id)
		f.Close()
		if kind == "tracefail" {
			os.Exit(1)
		}
	case mode == "sleep":
		time.Sleep(time.Minute)
	case mode == "spawn" || mode == "straggler":
		// A grandchild that holds the pipe (spawn) or not (straggler) and outlives
		// this process unless the job ends it.
		exe, _ := os.Executable()
		child := exec.Command(exe, "sleep")
		child.Env = append(os.Environ(), fakeModeEnv+"=1")
		if mode == "spawn" {
			child.Stdout, child.Stderr = os.Stdout, os.Stderr
		}
		if err := child.Start(); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(9)
		}
		if err := os.WriteFile(os.Getenv(fakePIDEnv), []byte(fmt.Sprint(child.Process.Pid)), 0o666); err != nil {
			os.Exit(9)
		}
		if mode == "spawn" {
			time.Sleep(time.Minute)
		}
	default:
		fmt.Fprintln(os.Stderr, "unknown fake mode", mode)
		os.Exit(9)
	}
}

// recordProgress remembers every report.
type recordProgress struct {
	mu     sync.Mutex
	steps  []string
	counts [][2]int
	dones  int
}

func (r *recordProgress) Step(name string) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.steps = append(r.steps, name)
}
func (r *recordProgress) Bytes(int64, int64) {}
func (r *recordProgress) Count(done, total int) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.counts = append(r.counts, [2]int{done, total})
}
func (r *recordProgress) Warn(string) {}
func (r *recordProgress) Done() {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.dones++
}

// fakeEnv is the environment of the fake tools.
func fakeEnv(extra ...string) []string {
	return append(append(os.Environ(), fakeModeEnv+"=1"), extra...)
}

// fakeCommand runs the test binary in the given mode. The mode is the last
// argument; before it come the arguments the command needs to look like its real
// counterpart.
func fakeCommand(t *testing.T, id, mode string, before ...string) Command {
	t.Helper()
	exe, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	return Command{ID: id, Dir: t.TempDir(), Args: append(append([]string{exe}, before...), mode)}
}

func TestPlanGolden(t *testing.T) {
	// The root has no drive letter, so the expected values are the same on every
	// system once separators are normalised.
	root := filepath.FromSlash("/w")
	cmake := filepath.Join(root, "tools", "cmake", "bin", "cmake.exe")
	python := filepath.Join(root, "tools", "python", "python.exe")
	ninja := filepath.Join(root, "tools", "ninja", "ninja.exe")
	src := filepath.Join(root, "src")
	cfg := Config{
		Work:  workdir.Dir{Root: root},
		Src:   src,
		Tools: toolchain.Tools{CMake: cmake, Python: python, Ninja: ninja},
		Jobs:  14,
	}

	configure := func(msvcArgs ...string) []string {
		args := []string{cmake, "--preset", "release", "--fresh",
			"-DTOX2_EBOOT_BIN=/w/inputs/EBOOT.BIN", "-DTOX2_PUP=/w/inputs/PS3UPDAT.PUP",
			"-DTOX2_ENABLE_DLSS=OFF", "-DPython3_EXECUTABLE=/w/tools/python/python.exe"}
		args = append(args, msvcArgs...)
		return append(args, "-DCMAKE_MAKE_PROGRAM=/w/tools/ninja/ninja.exe")
	}
	common := [][]string{
		{cmake, "--build", "--preset", "release", "--target", "tox2_inputs"},
		{python, "-B", "tools/ps3tool.py", "emit", "generated/inputs/EBOOT.elf", "--chunks", "256", "--out", "generated/ppu"},
		{python, "-B", "tools/ps3tool.py", "emit", "generated/inputs/libsre.reloc.elf", "--db", "config/libsre_functions.json",
			"--symbol-prefix", "libsre", "--chunks", "4", "--out", "generated/ppu/libsre", "--max-unhandled", "0"},
		{python, "-B", "tools/ps3tool.py", "spu-emit", "--eboot", "generated/inputs/EBOOT.elf",
			"--libsre", "generated/inputs/libsre.reloc.elf", "--out", "generated/ppu/spu", "--max-unhandled", "0"},
		{python, "-B", "tools/pvp/pvp_instrument.py", "--if-needed"},
		{cmake, "--preset", "release", "-DTOX2_PPU_GENERATED_DIR=/w/src/generated/ppu"},
		{cmake, "--build", "--preset", "release", "--target", "tox2_game", "--", "-j", "14"},
	}
	ids := []string{"configure", "inputs", "emit-eboot", "emit-libsre", "emit-spu", "pvp-instrument", "configure-generated", "game"}

	for _, tc := range []struct {
		name string
		msvc *toolchain.MSVC
		want []string
	}{
		{"xwin", &toolchain.MSVC{Kind: "xwin", CMakeArgs: []string{"-DCMAKE_TOOLCHAIN_FILE=/w/msvc/toolchain.cmake"}},
			configure("-DCMAKE_TOOLCHAIN_FILE=/w/msvc/toolchain.cmake")},
		{"vs", &toolchain.MSVC{Kind: "vs", Env: map[string]string{"VCToolsInstallDir": "x"}}, configure()},
		{"none", nil, configure()},
	} {
		t.Run(tc.name, func(t *testing.T) {
			c := cfg
			c.MSVC = tc.msvc
			got := Plan(c)
			for _, cmd := range got {
				if steps[cmd.ID].title == "" {
					t.Errorf("step %q has no title in the steps table", cmd.ID)
				}
			}
			want := append([][]string{tc.want}, common...)
			if len(got) != len(want) {
				t.Fatalf("Plan returned %d commands, want %d", len(got), len(want))
			}
			for i := range want {
				if got[i].ID != ids[i] || got[i].Dir != src || !slices.Equal(got[i].Args, want[i]) {
					t.Errorf("command %d:\n got %q in %q (%s)\nwant %q in %q (%s)",
						i, got[i].Args, got[i].Dir, got[i].ID, want[i], src, ids[i])
				}
			}
		})
	}

	t.Run("jobs below one", func(t *testing.T) {
		c := cfg
		c.Jobs = 0
		last := Plan(c)[len(Plan(c))-1].Args
		if !slices.Equal(last[len(last)-2:], []string{"-j", "1"}) {
			t.Errorf("game command ends with %q, want -j 1", last[len(last)-2:])
		}
	})
}

func TestEnvironment(t *testing.T) {
	t.Setenv("VULKAN_SDK", "parent-sdk")
	t.Setenv("VCToolsInstallDir", "parent-vc")
	root := filepath.Join(t.TempDir(), "w")
	c := Config{
		Work:      workdir.Dir{Root: root},
		Tools:     toolchain.Tools{Bin: []string{filepath.Join(root, "tools", "llvm", "bin")}},
		MSVC:      &toolchain.MSVC{Kind: "vs", Env: map[string]string{"VCToolsInstallDir": "chosen-vc"}},
		VulkanSDK: filepath.Join(root, "vulkan"),
	}
	env := Environment(c)
	get := func(name string) []string {
		var values []string
		for _, kv := range env {
			if k, v, _ := strings.Cut(kv, "="); strings.EqualFold(k, name) {
				values = append(values, v)
			}
		}
		return values
	}
	if got := get("VULKAN_SDK"); !slices.Equal(got, []string{c.VulkanSDK}) {
		t.Errorf("VULKAN_SDK = %q, want only %q", got, c.VulkanSDK)
	}
	if got := get("VCToolsInstallDir"); !slices.Equal(got, []string{"chosen-vc"}) {
		t.Errorf("VCToolsInstallDir = %q, want only chosen-vc", got)
	}
}

func TestNinjaStatusParse(t *testing.T) {
	for _, tc := range []struct {
		line        string
		done, total int
		ok          bool
	}{
		{"[1/472] Building CXX object runtime/CMakeFiles/x.obj", 1, 472, true},
		{"[471/472] Linking CXX executable bin\\tox2_game.exe", 471, 472, true},
		{"[0/1] ", 0, 1, true},
		{"[12/812] ", 12, 812, true},
		{"[12/812]", 0, 0, false}, // no separator: not made by the status format
		{"[ 33%] Building", 0, 0, false},
		{"  [1/2] indented", 0, 0, false},
		{"FAILED: [1/2] x", 0, 0, false},
		{"[a/b] x", 0, 0, false},
		{"[99999999999999999999/2] x", 0, 0, false},
		{"", 0, 0, false},
	} {
		done, total, ok := parseNinjaStatus(tc.line)
		if done != tc.done || total != tc.total || ok != tc.ok {
			t.Errorf("parseNinjaStatus(%q) = %d, %d, %v; want %d, %d, %v", tc.line, done, total, ok, tc.done, tc.total, tc.ok)
		}
	}
}

func TestJobsDefault(t *testing.T) {
	const gib = 1 << 30
	for _, tc := range []struct {
		cpus int
		ram  uint64
		want int
	}{
		{16, 8 * gib, 14}, // (8 - 2) GiB / 422.7 MiB = 14.5
		{4, 64 * gib, 4},
		{16, 1 * gib, 1},
		{16, 2 * gib, 1},
		{16, 2*gib + workdir.PerJobPeak - 1, 1},
		{16, 2*gib + 3*workdir.PerJobPeak, 3},
		{0, 64 * gib, 1},
		{1, 0, 1},
	} {
		if got := DefaultJobs(tc.cpus, tc.ram); got != tc.want {
			t.Errorf("DefaultJobs(%d, %d) = %d, want %d", tc.cpus, tc.ram, got, tc.want)
		}
	}
}

func TestFailureTailPrinted(t *testing.T) {
	logFile, err := os.Create(filepath.Join(t.TempDir(), "launcher.log"))
	if err != nil {
		t.Fatal(err)
	}
	defer logFile.Close()
	p := &recordProgress{}
	err = Run(context.Background(), []Command{fakeCommand(t, "game", "fail")}, fakeEnv(), nil, logFile, p)
	if err == nil {
		t.Fatal("a failing command gave no error")
	}
	msg := err.Error()
	// 101 lines were printed: the 100 numbered ones and the long one; the tail is the last 40.
	for _, want := range []string{"line 99", "line 61", "Building tox2_game failed", "exit status 3", logFile.Name()} {
		if !strings.Contains(msg, want) {
			t.Errorf("error does not contain %q; error text follows\n%.2000s", want, msg)
		}
	}
	if strings.Contains(msg, "line 60\n") || strings.Contains(msg, "line 0\n") {
		t.Errorf("error holds more than the last %d lines:\n%.3000s", tailLines, msg)
	}
	if len(msg) > 20000 {
		t.Errorf("the error is %d bytes long; a very long line must be shortened", len(msg))
	}
	log, err := os.ReadFile(logFile.Name())
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(log), "line 0\n") || !strings.Contains(string(log), strings.Repeat("x", 200000)) {
		t.Error("the log lacks the complete output")
	}
	if p.dones != 1 || len(p.steps) != 1 {
		t.Errorf("steps %q, dones %d; want the step closed after a failure", p.steps, p.dones)
	}
}

func TestFailureOutputWithoutFile(t *testing.T) {
	var log bytes.Buffer
	err := Run(context.Background(), []Command{fakeCommand(t, "x", "fail")}, fakeEnv(), nil, &log, &recordProgress{})
	if err == nil || strings.Contains(err.Error(), "full output is in") {
		t.Errorf("error = %v; a log that is not a file has no name to give", err)
	}
}

func TestProgressCountsOnlyBuilds(t *testing.T) {
	var log bytes.Buffer
	p := &recordProgress{}
	cmds := []Command{
		fakeCommand(t, "text", "text"),
		fakeCommand(t, "game", "ninja", "--build"),
	}
	if err := Run(context.Background(), cmds, fakeEnv(), nil, &log, p); err != nil {
		t.Fatal(err)
	}
	want := [][2]int{{1, 3}, {2, 3}, {3, 3}}
	if !slices.Equal(p.counts, want) {
		t.Errorf("counts = %v, want %v (the [1/3] of the non-build command is not progress)", p.counts, want)
	}
	if !strings.Contains(log.String(), "warning: something") || !strings.Contains(log.String(), "[3/3] Linking game") {
		t.Errorf("the log lacks the output:\n%s", log.String())
	}
}

func TestRunEnvironment(t *testing.T) {
	t.Setenv("BUILD_TEST_LEAK", "yes")
	var log bytes.Buffer
	env := []string{fakeModeEnv + "=1"}
	if root := os.Getenv("SystemRoot"); root != "" {
		env = append(env, "SystemRoot="+root)
	}
	if err := Run(context.Background(), []Command{fakeCommand(t, "x", "env")}, env, nil, &log, &recordProgress{}); err != nil {
		t.Fatal(err)
	}
	out := log.String()
	if !strings.Contains(out, "NINJA_STATUS=[%f/%t] \n") && !strings.Contains(out, "NINJA_STATUS=[%f/%t] \r\n") {
		t.Errorf("NINJA_STATUS is not set for the command:\n%s", out)
	}
	if !strings.Contains(out, "LEAK=\n") && !strings.Contains(out, "LEAK=\r\n") {
		t.Errorf("the command received a variable of the launcher's own environment:\n%s", out)
	}
}

func TestRunRefusesBadInput(t *testing.T) {
	var log bytes.Buffer
	ok := fakeCommand(t, "x", "ok")
	if err := Run(context.Background(), []Command{ok}, nil, nil, &log, &recordProgress{}); err == nil {
		t.Error("an empty environment was accepted; the command would inherit the launcher's")
	}
	bare := Command{ID: "x", Dir: t.TempDir(), Args: []string{"cmake", "--version"}}
	if err := Run(context.Background(), []Command{bare}, fakeEnv(), nil, &log, &recordProgress{}); err == nil {
		t.Error("a tool without an absolute path was accepted")
	}
	if err := Run(context.Background(), []Command{{ID: "x"}}, fakeEnv(), nil, &log, &recordProgress{}); err == nil {
		t.Error("a command without arguments was accepted")
	}
}

func TestResumeSkipsDoneSteps(t *testing.T) {
	work := workdir.Dir{Root: t.TempDir()}
	trace := filepath.Join(t.TempDir(), "trace")
	env := fakeEnv(fakeTraceEnv + "=" + trace)
	ran := func() []string {
		b, _ := os.ReadFile(trace)
		os.Remove(trace)
		return strings.Fields(string(b))
	}
	mk := func(failing string) []Command {
		var cmds []Command
		for _, id := range []string{"a", "b", "c"} {
			mode := "trace:" + id
			if id == failing {
				mode = "tracefail:" + id
			}
			cmds = append(cmds, fakeCommand(t, id, mode))
		}
		return cmds
	}
	state := func() *workdir.State {
		s, err := work.LoadState("commit", "eboot")
		if err != nil {
			t.Fatal(err)
		}
		return s
	}
	run := func(cmds []Command) error {
		return Run(context.Background(), cmds, env, state(), &bytes.Buffer{}, &recordProgress{})
	}

	if err := run(mk("b")); err == nil {
		t.Fatal("the failing step gave no error")
	}
	if got := ran(); !slices.Equal(got, []string{"a", "b"}) {
		t.Errorf("first run executed %v, want [a b]", got)
	}
	// The retry starts at the failed step.
	if err := run(mk("")); err != nil {
		t.Fatal(err)
	}
	if got := ran(); !slices.Equal(got, []string{"b", "c"}) {
		t.Errorf("second run executed %v, want [b c]", got)
	}
	if err := run(mk("")); err != nil {
		t.Fatal(err)
	}
	if got := ran(); len(got) != 0 {
		t.Errorf("a finished run executed %v again", got)
	}

	// A step runs again when an earlier one did: it may depend on that result.
	// Here only a and c are recorded, so b runs and drags c with it.
	other := workdir.Dir{Root: t.TempDir()}
	if err := other.Prepare(); err != nil {
		t.Fatal(err)
	}
	s, err := other.LoadState("commit", "eboot")
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"build:a", "build:c"} {
		if err := s.MarkDone(id); err != nil {
			t.Fatal(err)
		}
	}
	if err := Run(context.Background(), mk(""), env, s, &bytes.Buffer{}, &recordProgress{}); err != nil {
		t.Fatal(err)
	}
	if got := ran(); !slices.Equal(got, []string{"b", "c"}) {
		t.Errorf("run with a gap executed %v, want [b c]", got)
	}

	// A recorded step whose output is gone runs again.
	cmd := fakeCommand(t, "inputs", "trace:inputs")
	s, err = other.LoadState("commit", "eboot")
	if err != nil {
		t.Fatal(err)
	}
	if err := s.MarkDone("build:inputs"); err != nil {
		t.Fatal(err)
	}
	if err := Run(context.Background(), []Command{cmd}, env, s, &bytes.Buffer{}, &recordProgress{}); err != nil {
		t.Fatal(err)
	}
	if got := ran(); !slices.Equal(got, []string{"inputs"}) {
		t.Errorf("a step without its outputs executed %v, want [inputs]", got)
	}
	for _, rel := range steps["inputs"].outputs {
		path := filepath.Join(cmd.Dir, filepath.FromSlash(rel))
		if err := os.MkdirAll(filepath.Dir(path), 0o777); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, nil, 0o666); err != nil {
			t.Fatal(err)
		}
	}
	if err := Run(context.Background(), []Command{cmd}, env, s, &bytes.Buffer{}, &recordProgress{}); err != nil {
		t.Fatal(err)
	}
	if got := ran(); len(got) != 0 {
		t.Errorf("a step with its outputs executed %v again", got)
	}
}

func TestRunCancel(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- Run(ctx, []Command{fakeCommand(t, "x", "sleep")}, fakeEnv(), nil, &bytes.Buffer{}, &recordProgress{})
	}()
	time.Sleep(500 * time.Millisecond)
	cancel()
	select {
	case err := <-done:
		if !errors.Is(err, context.Canceled) {
			t.Errorf("Run returned %v, want context.Canceled", err)
		}
	case <-time.After(20 * time.Second):
		t.Fatal("Run did not return after the context was cancelled")
	}
}
