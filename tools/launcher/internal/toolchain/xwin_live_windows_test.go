//go:build live

package toolchain

import (
	"context"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

const xwinHelloCMake = `cmake_minimum_required(VERSION 3.29)
project(hello CXX)
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_executable(hello hello.cpp)
# The cache variables CMAKE_CXX_FLAGS and CMAKE_EXE_LINKER_FLAGS would replace the
# flags of the toolchain file, so the verbose options are set on the target.
target_compile_options(hello PRIVATE -v)
target_link_options(hello PRIVATE -Wl,/verbose)
`

var slashRuns = regexp.MustCompile(`/+`)

// normalizePaths lower-cases text and writes every path separator as a single
// forward slash, so that one search string finds a path however a tool printed it.
func normalizePaths(s string) string {
	return slashRuns.ReplaceAllString(strings.ToLower(strings.ReplaceAll(s, `\`, "/")), "/")
}

// TestLiveXwinHello splats the Microsoft packages with the pinned xwin, then
// configures, compiles and links a C++26 program that uses <print> through
// CMake with the returned toolchain file. The compile and link output must name
// no path of the installed Visual Studio or the system Windows Kits, and the
// copied runtime DLLs must start the program.
func TestLiveXwinHello(t *testing.T) {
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
	names := []string{"llvm", "cmake", "ninja"}
	// The seed has no channel manifest; that one is downloaded.
	if seedDir != "" {
		for _, name := range append([]string{"xwin", "vc-crt-redist"}, names...) {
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
	p := ui.NewConsoleProgress(os.Stdout)
	if err := Provision(context.Background(), d, tools, names, p); err != nil {
		t.Fatal(err)
	}

	msvc, err := ProvisionXwin(context.Background(), d, tools, p)
	if err != nil {
		t.Fatal(err)
	}
	t.Logf("Kind=%s CMakeArgs=%v CRTDLLs=%v", msvc.Kind, msvc.CMakeArgs, msvc.CRTDLLs)
	if msvc.Kind != "xwin" {
		t.Errorf("Kind = %q, want xwin", msvc.Kind)
	}
	if len(msvc.CRTDLLs) != 4 {
		t.Errorf("CRTDLLs has %d entries, want 4", len(msvc.CRTDLLs))
	}
	for _, dll := range msvc.CRTDLLs {
		if _, err := os.Stat(dll); err != nil {
			t.Error(err)
		}
	}
	if _, err := os.Stat(d.XwinCache()); err == nil {
		t.Errorf("%s still exists after the splat", d.XwinCache())
	}

	paths := Paths(d)
	env := ChildEnv(d, paths, msvc.Env)
	src := filepath.Join(d.Tmp(), "xwin-hello", "src")
	build := filepath.Join(d.Tmp(), "xwin-hello", "build")
	if err := os.RemoveAll(filepath.Dir(src)); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(src, 0o777); err != nil {
		t.Fatal(err)
	}
	for name, content := range map[string]string{"CMakeLists.txt": xwinHelloCMake, "hello.cpp": helloPrint} {
		if err := os.WriteFile(filepath.Join(src, name), []byte(content), 0o666); err != nil {
			t.Fatal(err)
		}
	}

	configure := append([]string{
		"-S", src, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_MAKE_PROGRAM=" + paths.Ninja,
		"-DCMAKE_CXX_COMPILER=" + filepath.Join(filepath.Dir(paths.Clang), "clang++.exe"),
		"-DCMAKE_CXX_COMPILER_TARGET=x86_64-pc-windows-msvc", "-DCMAKE_LINKER_TYPE=LLD",
	}, msvc.CMakeArgs...)
	out, err := runTool(t, d.Tmp(), env, paths.CMake, configure...)
	if err != nil {
		t.Fatal(err)
	}
	buildOut, err := runTool(t, d.Tmp(), env, paths.CMake, "--build", build, "--", "-v")
	if err != nil {
		t.Fatal(err)
	}
	out += buildOut
	if log, err := os.ReadFile(filepath.Join(build, "CMakeFiles", "CMakeConfigureLog.yaml")); err == nil {
		out += string(log)
	}

	// Everything that would show a Visual Studio or a system SDK in the output:
	// the default Visual Studio folder, the installation that DetectVS finds, and
	// the Windows Kits root of the registry.
	forbidden := []string{"microsoft visual studio"}
	if vs, err := DetectVS(23); err == nil && vs != nil {
		if vsRoot, _, ok := strings.Cut(normalizePaths(vs.Env["VCToolsInstallDir"]), "/vc/tools/"); ok {
			forbidden = append(forbidden, vsRoot)
		}
	}
	if kits, err := readKitsRoot(); err == nil && kits != "" {
		forbidden = append(forbidden, strings.TrimSuffix(normalizePaths(kits), "/"))
	}
	normalized := normalizePaths(out)
	// Positive control: a count of 0 proves nothing if the verbose output of the
	// compiler and linker was not captured.
	sysroot := normalizePaths(d.Msvc())
	for _, want := range []string{sysroot + "/vc/tools/msvc/", sysroot + "/windows kits/10/"} {
		if !strings.Contains(normalized, want) {
			t.Errorf("the output never mentions %q", want)
		}
	}
	for _, s := range forbidden {
		if n := strings.Count(normalized, s); n != 0 {
			t.Errorf("%d occurrences of %q in the configure and build output", n, s)
		} else {
			t.Logf("0 occurrences of %q", s)
		}
	}

	// The runtime DLLs from the package are what lets the program start with
	// only the system directories on PATH.
	exe := filepath.Join(build, "hello.exe")
	for _, dll := range msvc.CRTDLLs {
		if err := copyFile(dll, filepath.Join(build, filepath.Base(dll))); err != nil {
			t.Fatal(err)
		}
	}
	run, err := runTool(t, build, env, exe)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(run, "hello 42") {
		t.Errorf("hello.exe printed %q", run)
	}
}
