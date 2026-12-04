//go:build windows

package toolchain

import (
	"archive/zip"
	"bytes"
	"context"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/workdir"
)

const goldenToolchain = `# Native Windows build against an xwin splat (--use-winsysroot-style). Both the compiler driver and
# lld-link get the sysroot: without /winsysroot, lld-link still searches an installed Visual Studio.
set(TOX2_XWIN_ROOT "work/msvc")
set(CMAKE_C_FLAGS_INIT "-Xmicrosoft-windows-sys-root ${TOX2_XWIN_ROOT} -fms-compatibility-version=19.52")
set(CMAKE_CXX_FLAGS_INIT "${CMAKE_C_FLAGS_INIT}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-Wl,/winsysroot:${TOX2_XWIN_ROOT}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-Wl,/winsysroot:${TOX2_XWIN_ROOT}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-Wl,/winsysroot:${TOX2_XWIN_ROOT}")
# try_compile defaults to the Debug configuration, which links msvcrtd.lib. The splat has no debug
# CRT libraries (xwin splat without --include-debug-libs), and only Release is built.
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)
`

func TestToolchainTemplate(t *testing.T) {
	got, err := renderToolchain("work/msvc", "14.52")
	if err != nil {
		t.Fatal(err)
	}
	if got != goldenToolchain {
		t.Errorf("toolchain file differs from the golden text:\n%s", got)
	}
}

func TestToolchainRejectsUnsafeRoot(t *testing.T) {
	for _, root := range []string{"w/a b/msvc", "w/a,b/msvc", "w/a;b/msvc", `w/a"b/msvc`, "w/a$b/msvc", `w\a\msvc`} {
		if _, err := renderToolchain(root, "14.52"); err == nil {
			t.Errorf("root %q accepted", root)
		}
	}
}

func TestCompatVersion(t *testing.T) {
	for crt, want := range map[string]string{"14.52": "19.52", "14.44": "19.44"} {
		if got, err := compatVersion(crt); err != nil || got != want {
			t.Errorf("compatVersion(%q) = %q, %v; want %q", crt, got, err, want)
		}
	}
	for _, crt := range []string{"", "14", "14.", "15.52", "14.5x", "14.52.1"} {
		if _, err := compatVersion(crt); err == nil {
			t.Errorf("compatVersion(%q) succeeded", crt)
		}
	}
}

func TestXwinArgs(t *testing.T) {
	d := workdir.Dir{Root: "work"}
	manifest := filepath.Join("work", "downloads", "VisualStudio.18.Release.chman")
	got := xwinArgs(d, manifest)
	want := []string{
		"--accept-license",
		"--cache-dir", filepath.Join("work", "xwin-cache"),
		"--manifest", manifest,
		"--crt-version", "14.52",
		"--sdk-version", "10.0.28000",
		"--arch", "x86_64",
		"--variant", "desktop",
		"splat",
		"--use-winsysroot-style",
		"--preserve-ms-arch-notation",
		"--disable-symlinks",
		"--output", filepath.Join("work", "msvc"),
	}
	if !slices.Equal(got, want) {
		t.Errorf("xwin arguments:\n got %q\nwant %q", got, want)
	}
}

// writeVsix writes a zip with the given members and returns its path.
func writeVsix(t *testing.T, members map[string]string) string {
	t.Helper()
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)
	for name, content := range members {
		w, err := zw.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write([]byte(content)); err != nil {
			t.Fatal(err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	file := filepath.Join(t.TempDir(), "redist.vsix")
	if err := os.WriteFile(file, buf.Bytes(), 0o666); err != nil {
		t.Fatal(err)
	}
	return file
}

func fixtureVsix(t *testing.T) map[string]string {
	t.Helper()
	const crt = "Contents/VC/Redist/MSVC/14.52.37025/x64/Microsoft.VC145.CRT/"
	members := map[string]string{
		"[Content_Types].xml":  "<xml/>",
		crt + "msvcp140_1.dll": "not needed",
		"Contents/VC/Redist/MSVC/14.52.37025/debug_nonredist/x64/Microsoft.VC145.DebugCRT/msvcp140d.dll": "debug",
		"Contents/VC/Redist/MSVC/14.52.37025/x64/Microsoft.VC145.OpenMP/vcomp140.dll":                    "openmp",
	}
	for _, name := range crtDLLNames {
		members[crt+name] = "content of " + name
	}
	return members
}

func TestExtractCRTDLLs(t *testing.T) {
	dest := filepath.Join(t.TempDir(), "crt")
	if err := extractCRTDLLs(writeVsix(t, fixtureVsix(t)), dest); err != nil {
		t.Fatal(err)
	}
	entries, err := os.ReadDir(dest)
	if err != nil {
		t.Fatal(err)
	}
	var names []string
	for _, e := range entries {
		names = append(names, e.Name())
	}
	if want := slices.Sorted(slices.Values(crtDLLNames)); !slices.Equal(names, want) {
		t.Errorf("extracted %v, want exactly %v", names, want)
	}
	for _, name := range crtDLLNames {
		data, err := os.ReadFile(filepath.Join(dest, name))
		if err != nil || string(data) != "content of "+name {
			t.Errorf("%s: %q, %v", name, data, err)
		}
	}
}

func TestExtractCRTDLLsErrors(t *testing.T) {
	missing := fixtureVsix(t)
	delete(missing, "Contents/VC/Redist/MSVC/14.52.37025/x64/Microsoft.VC145.CRT/vcruntime140_1.dll")
	twice := fixtureVsix(t)
	twice["Contents/VC/Redist/MSVC/14.52.99999/x64/Microsoft.VC145.CRT/msvcp140.dll"] = "second"
	for name, members := range map[string]map[string]string{"missing": missing, "twice": twice} {
		if err := extractCRTDLLs(writeVsix(t, members), filepath.Join(t.TempDir(), "crt")); err == nil {
			t.Errorf("%s: no error", name)
		}
	}
}

// TestProvisionXwinSkipsFinishedSplat checks that a splat completed for the same
// pins is used again: no tool is unpacked and no request is made, which the
// unreachable URLs would turn into errors.
func TestProvisionXwinSkipsFinishedSplat(t *testing.T) {
	d := testDir(t)
	pin := func(name string) pins.Tool {
		return pins.Tool{Name: name, URL: "https://invalid.example/" + name + ".bin", SHA256: strings.Repeat("ab", 32), Size: 1}
	}
	tools := []pins.Tool{pin("xwin"), pin("vs-channel-manifest"), pin("vc-crt-redist")}

	if err := os.MkdirAll(filepath.Join(d.Msvc(), "crt"), 0o777); err != nil {
		t.Fatal(err)
	}
	files := []string{filepath.Join(d.Msvc(), "toolchain.cmake")}
	for _, name := range crtDLLNames {
		files = append(files, filepath.Join(d.Msvc(), "crt", name))
	}
	for _, f := range files {
		if err := os.WriteFile(f, []byte("x"), 0o666); err != nil {
			t.Fatal(err)
		}
	}
	if err := fetch.WriteMarker(d.Msvc(), xwinMarker(tools[0], tools[1], tools[2])); err != nil {
		t.Fatal(err)
	}

	msvc, err := ProvisionXwin(context.Background(), d, tools, &recordProgress{})
	if err != nil {
		t.Fatal(err)
	}
	if msvc.Kind != "xwin" {
		t.Errorf("Kind = %q", msvc.Kind)
	}
	if want := "-DCMAKE_TOOLCHAIN_FILE=" + filepath.ToSlash(filepath.Join(d.Msvc(), "toolchain.cmake")); !slices.Equal(msvc.CMakeArgs, []string{want}) {
		t.Errorf("CMakeArgs = %q, want [%q]", msvc.CMakeArgs, want)
	}
	if !slices.Equal(msvc.CRTDLLs, files[1:]) {
		t.Errorf("CRTDLLs = %q, want %q", msvc.CRTDLLs, files[1:])
	}

	// A changed pin makes the splat stale: the run then goes on to the download,
	// which cannot succeed here.
	tools[2].SHA256 = strings.Repeat("cd", 32)
	if _, err := ProvisionXwin(cancelledContext(t), d, tools, &recordProgress{}); err == nil {
		t.Error("a changed pin did not trigger a new provisioning")
	}
}

func cancelledContext(t *testing.T) context.Context {
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	t.Cleanup(cancel)
	return ctx
}

// helperXwinEnv makes the test binary act as a fake xwin.
const helperXwinEnv = "FAKE_XWIN_MODE"

func TestFakeXwinProcess(t *testing.T) {
	switch os.Getenv(helperXwinEnv) {
	case "":
		return
	case "fail":
		for i := range 100 {
			fmt.Fprintf(os.Stderr, "\x1b[31mline %d\x1b[0m\n", i)
		}
		os.Exit(3)
	default:
		fmt.Println("splat done")
		os.Exit(0)
	}
}

func TestRunXwinLogsOutputAndReportsTail(t *testing.T) {
	d := testDir(t)
	exe, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	args := []string{"-test.run=^TestFakeXwinProcess$"}

	t.Setenv(helperXwinEnv, "ok")
	if err := runXwin(context.Background(), d, exe, args); err != nil {
		t.Fatal(err)
	}
	t.Setenv(helperXwinEnv, "fail")
	err = runXwin(context.Background(), d, exe, args)
	if err == nil {
		t.Fatal("a failing xwin gave no error")
	}
	msg := err.Error()
	for _, want := range []string{"line 99", "line 60", d.LogFile()} {
		if !strings.Contains(msg, want) {
			t.Errorf("error does not contain %q; error text follows\n%s", want, msg)
		}
	}
	if strings.Contains(msg, "line 59") || strings.Contains(msg, "\x1b") {
		t.Errorf("error holds more than the last %d lines or colour codes:\n%s", xwinLogTailLines, msg)
	}
	log, err := os.ReadFile(d.LogFile())
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(log), "splat done") || !strings.Contains(string(log), "line 0") {
		t.Errorf("the log lacks the output of both runs:\n%s", log)
	}
}
