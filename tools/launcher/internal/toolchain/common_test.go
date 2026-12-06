package toolchain

import (
	"archive/tar"
	"archive/zip"
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"maps"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"testing"

	"github.com/klauspost/compress/zstd"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// recordProgress remembers every report so tests can inspect the sequence.
type recordProgress struct {
	mu    sync.Mutex
	steps []string
	bytes [][2]int64
	dones int
}

func (r *recordProgress) Step(name string) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.steps = append(r.steps, name)
}
func (r *recordProgress) Bytes(done, total int64) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.bytes = append(r.bytes, [2]int64{done, total})
}
func (r *recordProgress) Count(int, int) {}
func (r *recordProgress) Warn(string)    {}
func (r *recordProgress) Done() {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.dones++
}

func testDir(t *testing.T) workdir.Dir {
	t.Helper()
	return workdir.Dir{Root: filepath.Join(t.TempDir(), "w")}
}

func TestPathsLayout(t *testing.T) {
	d := workdir.Dir{Root: filepath.Join(t.TempDir(), "w")}
	p := Paths(d)
	for name, got := range map[string]string{"clang": p.Clang, "cmake": p.CMake, "ninja": p.Ninja, "git": p.Git, "python": p.Python} {
		if !filepath.IsAbs(got) || !strings.HasPrefix(got, d.Tools()+string(filepath.Separator)) {
			t.Errorf("%s path %q is not below %s", name, got, d.Tools())
		}
	}
	if want := filepath.Join(d.Tools(), "llvm", "bin"); p.Bin[0] != want {
		t.Errorf("Bin[0] = %q, want the LLVM bin directory %q", p.Bin[0], want)
	}
	for _, exe := range []string{p.Clang, p.CMake, p.Ninja, p.Git, p.Python} {
		if !slices.Contains(p.Bin, filepath.Dir(exe)) {
			t.Errorf("the directory of %s is not in Bin", exe)
		}
	}
}

func TestChildEnvDropsUserVars(t *testing.T) {
	d := workdir.Dir{Root: filepath.Join(t.TempDir(), "w")}
	tools := Paths(d)
	sysRoot := filepath.Join(t.TempDir(), "win")

	dropped := []string{
		"PYTHONPATH", "PYTHONHOME", "CC", "CXX", "CFLAGS", "CXXFLAGS", "LDFLAGS", "CMAKE_GENERATOR",
		"CMAKE_PREFIX_PATH", "VCPKG_ROOT", "INCLUDE", "LIB", "LIBPATH", "VULKAN_SDK", "TOX2_GAME_DIR", "NINJA_STATUS",
		"GIT_DIR", "GIT_CONFIG_COUNT", "VCToolsInstallDir", "VCINSTALLDIR", "EXTERNAL_INCLUDE", "LINK", "_LINK_",
		"VSCMD_ARG_TGT_ARCH", "VCToolsRedistDir", "VCToolsVersion", "VSINSTALLDIR", "DevEnvDir", "WindowsSdkDir",
		"WindowsSDKVersion", "UniversalCRTSdkDir", "UCRTVersion", "CL", "_CL_",
	}
	for _, name := range dropped {
		t.Setenv(name, "parent-"+name)
	}
	kept := map[string]string{
		"SystemRoot": sysRoot, "ProgramFiles(x86)": "pf86", "ComSpec": "cmd", "HTTPS_PROXY": "http://proxy.example:3128",
		"USERPROFILE": "profile",
	}
	for name, value := range kept {
		t.Setenv(name, value)
	}
	t.Setenv("PATH", "parent-path")
	t.Setenv("TEMP", "parent-temp")
	t.Setenv("TMP", "parent-tmp")

	extra := map[string]string{"VULKAN_SDK": "vk", "VCToolsInstallDir": "vs", "NINJA_STATUS": "[%f/%t] "}
	env := ChildEnv(d, tools, extra)

	got := map[string]string{}
	for _, kv := range env {
		name, value, ok := strings.Cut(kv[1:], "=")
		if !ok {
			t.Fatalf("malformed entry %q", kv)
		}
		name = kv[:1] + name
		upper := strings.ToUpper(name)
		if _, dup := got[upper]; dup {
			t.Errorf("%s appears twice", name)
		}
		got[upper] = value
	}

	for _, name := range dropped {
		upper := strings.ToUpper(name)
		if v, ok := got[upper]; ok && strings.HasPrefix(v, "parent-") {
			t.Errorf("%s from the parent survived", name)
		}
	}
	for name, want := range kept {
		if got[strings.ToUpper(name)] != want {
			t.Errorf("%s = %q, want %q", name, got[strings.ToUpper(name)], want)
		}
	}
	for name, want := range extra {
		if got[strings.ToUpper(name)] != want {
			t.Errorf("%s = %q, want the extra value %q", name, got[strings.ToUpper(name)], want)
		}
	}

	wantPath := slices.Concat(tools.Bin, []string{
		filepath.Join(sysRoot, "System32"), sysRoot, filepath.Join(sysRoot, "System32", "Wbem"),
	})
	if got["PATH"] != strings.Join(wantPath, string(os.PathListSeparator)) {
		t.Errorf("PATH = %q\nwant   %q", got["PATH"], strings.Join(wantPath, string(os.PathListSeparator)))
	}
	if !strings.HasPrefix(got["PATH"], filepath.Join(d.Tools(), "llvm", "bin")+string(os.PathListSeparator)) {
		t.Errorf("PATH does not start with the LLVM bin directory: %q", got["PATH"])
	}
	for _, name := range []string{"TEMP", "TMP"} {
		if got[name] != d.Tmp() {
			t.Errorf("%s = %q, want %q", name, got[name], d.Tmp())
		}
	}
	if got["GIT_CONFIG_NOSYSTEM"] != "1" || got["GIT_CONFIG_GLOBAL"] != d.GitConfig() {
		t.Errorf("git configuration variables: NOSYSTEM=%q GLOBAL=%q", got["GIT_CONFIG_NOSYSTEM"], got["GIT_CONFIG_GLOBAL"])
	}
	if _, ok := got["GIT_DIR"]; ok {
		t.Error("GIT_DIR survived")
	}
	if _, ok := got["GIT_CONFIG_COUNT"]; ok {
		t.Error("GIT_CONFIG_COUNT survived")
	}
}

func TestPythonPth(t *testing.T) {
	d := testDir(t)
	dir := filepath.Join(d.Tools(), "python")
	if err := os.MkdirAll(dir, 0o777); err != nil {
		t.Fatal(err)
	}
	shipped := "python314.zip\r\n.\r\n\r\n# Uncomment to run site.main() automatically\r\n#import site\r\n"
	if err := os.WriteFile(filepath.Join(dir, "python314._pth"), []byte(shipped), 0o666); err != nil {
		t.Fatal(err)
	}
	if err := writePythonPth(d, "3.14.10"); err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(filepath.Join(dir, "python314._pth"))
	if err != nil {
		t.Fatal(err)
	}
	lines := strings.Split(strings.TrimSuffix(strings.ReplaceAll(string(got), "\r\n", "\n"), "\n"), "\n")
	want := []string{"python314.zip", ".", filepath.Join("..", "..", "src", "tools")}
	if !slices.Equal(lines, want) {
		t.Fatalf("python314._pth lines = %q, want %q", lines, want)
	}
	// The relative entry must lead from the _pth file's directory to <work>/src/tools.
	if resolved := filepath.Join(dir, lines[2]); resolved != filepath.Join(d.Src(), "tools") {
		t.Errorf("third entry resolves to %q, want %q", resolved, filepath.Join(d.Src(), "tools"))
	}
	for _, bad := range []string{"3", "x.14.1", "3.y"} {
		if err := writePythonPth(d, bad); err == nil {
			t.Errorf("version %q accepted", bad)
		}
	}
}

func zipBytes(t *testing.T, files map[string]string) []byte {
	t.Helper()
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)
	for _, name := range slices.Sorted(maps.Keys(files)) {
		w, err := zw.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write([]byte(files[name])); err != nil {
			t.Fatal(err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func tarZstBytes(t *testing.T, files map[string]string) []byte {
	t.Helper()
	var tarBuf bytes.Buffer
	tw := tar.NewWriter(&tarBuf)
	for _, name := range slices.Sorted(maps.Keys(files)) {
		hdr := &tar.Header{Name: name, Mode: 0o644, Size: int64(len(files[name])), Typeflag: tar.TypeReg}
		if err := tw.WriteHeader(hdr); err != nil {
			t.Fatal(err)
		}
		if _, err := tw.Write([]byte(files[name])); err != nil {
			t.Fatal(err)
		}
	}
	if err := tw.Close(); err != nil {
		t.Fatal(err)
	}
	var out bytes.Buffer
	zw, err := zstd.NewWriter(&out)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := zw.Write(tarBuf.Bytes()); err != nil {
		t.Fatal(err)
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	return out.Bytes()
}

// seed stores data as the finished download of a tool, so Provision finds it
// complete and makes no request, and returns the matching pin.
func seed(t *testing.T, d workdir.Dir, name, version, file, format, strip string, data []byte) pins.Tool {
	t.Helper()
	sum := sha256.Sum256(data)
	if err := os.MkdirAll(d.Downloads(), 0o777); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(d.Downloads(), file), data, 0o666); err != nil {
		t.Fatal(err)
	}
	return pins.Tool{
		Name: name, Version: version, URL: "https://downloads.invalid/dir/" + file,
		SHA256: hex.EncodeToString(sum[:]), Size: int64(len(data)), Format: format, Strip: strip,
	}
}

func TestProvisionFromSeededDownloads(t *testing.T) {
	d := testDir(t)
	tools := []pins.Tool{
		seed(t, d, "llvm", "1", "llvm-1.tar.zst", "tar.zst", "llvm-1",
			tarZstBytes(t, map[string]string{"llvm-1/bin/clang.exe": "clang", "llvm-1/LICENSE": "x"})),
		seed(t, d, "ninja", "1", "ninja-win.zip", "zip", "", zipBytes(t, map[string]string{"ninja.exe": "ninja"})),
		seed(t, d, "mingit", "2", "MinGit-2-64-bit.zip", "zip", "", zipBytes(t, map[string]string{"cmd/git.exe": "git"})),
		seed(t, d, "python", "3.14.10", "python-3.14.10-embed-amd64.zip", "zip", "",
			zipBytes(t, map[string]string{"python.exe": "py", "python314.zip": "z", "python314._pth": "python314.zip\r\n.\r\n"})),
		seed(t, d, "manifest", "1", "VisualStudio.Test.chman", "file", "", []byte("channel manifest")),
	}
	var total int64
	for _, tool := range tools {
		total += tool.Size
	}
	p := &recordProgress{}
	names := []string{"llvm", "ninja", "mingit", "python", "manifest", "ninja"}
	if err := Provision(context.Background(), d, tools, names, p); err != nil {
		t.Fatal(err)
	}

	paths := Paths(d)
	for _, f := range []string{paths.Clang, paths.Ninja, paths.Git, paths.Python} {
		if _, err := os.Stat(f); err != nil {
			t.Errorf("tool file missing: %v", err)
		}
	}
	if _, err := os.Stat(filepath.Join(d.Downloads(), "VisualStudio.Test.chman")); err != nil {
		t.Errorf("file-format download missing: %v", err)
	}
	if _, err := os.Stat(toolDir(d, "manifest")); err == nil {
		t.Error("a file-format tool was extracted")
	}
	pth, err := os.ReadFile(filepath.Join(d.Tools(), "python", "python314._pth"))
	if err != nil || !strings.Contains(string(pth), "src") {
		t.Errorf("python314._pth was not rewritten: %q, %v", pth, err)
	}
	for _, tool := range tools[:4] {
		if !fetch.MarkerMatches(toolDir(d, tool.Name), tool.SHA256) {
			t.Errorf("%s has no marker for its archive", tool.Name)
		}
	}

	// The summed line: one total for all downloads, never decreasing, ending
	// at the total. The duplicate name is downloaded once.
	if len(p.steps) != 1 || p.dones != 1 {
		t.Errorf("steps %q, done %d; want one step ended once", p.steps, p.dones)
	}
	last := int64(-1)
	for _, b := range p.bytes {
		if b[1] != total {
			t.Errorf("total = %d, want the summed pin sizes %d", b[1], total)
		}
		if b[0] < last {
			t.Errorf("the summed count went down: %d after %d", b[0], last)
		}
		last = b[0]
	}
	if last != total {
		t.Errorf("final count = %d, want %d", last, total)
	}
}

func TestProvisionSkipsFinishedTools(t *testing.T) {
	d := testDir(t)
	tool := seed(t, d, "ninja", "1", "ninja-win.zip", "zip", "", zipBytes(t, map[string]string{"ninja.exe": "ninja"}))
	if err := Provision(context.Background(), d, []pins.Tool{tool}, []string{"ninja"}, &recordProgress{}); err != nil {
		t.Fatal(err)
	}
	// With the marker present neither the archive nor the network is needed.
	if err := os.Remove(filepath.Join(d.Downloads(), "ninja-win.zip")); err != nil {
		t.Fatal(err)
	}
	p := &recordProgress{}
	if err := Provision(context.Background(), d, []pins.Tool{tool}, []string{"ninja"}, p); err != nil {
		t.Fatal(err)
	}
	if len(p.steps) != 0 || len(p.bytes) != 0 {
		t.Errorf("a finished tool produced output: steps %q, bytes %v", p.steps, p.bytes)
	}

	// A different pinned archive is extracted again.
	changed := seed(t, d, "ninja", "2", "ninja-win.zip", "zip", "", zipBytes(t, map[string]string{"ninja.exe": "ninja2"}))
	if err := Provision(context.Background(), d, []pins.Tool{changed}, []string{"ninja"}, &recordProgress{}); err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(Paths(d).Ninja)
	if err != nil || string(got) != "ninja2" {
		t.Errorf("ninja.exe = %q, %v; want the new archive's file", got, err)
	}
}

func TestProvisionUnknownTool(t *testing.T) {
	d := testDir(t)
	if err := Provision(context.Background(), d, nil, []string{"nothing"}, &recordProgress{}); err == nil {
		t.Fatal("an unknown tool name was accepted")
	}
}

func TestProvisionBadArchiveStopsWithError(t *testing.T) {
	d := testDir(t)
	good := seed(t, d, "ninja", "1", "ninja-win.zip", "zip", "", zipBytes(t, map[string]string{"ninja.exe": "ninja"}))
	// The archive matches its pin but holds an entry outside the strip directory.
	bad := seed(t, d, "cmake", "1", "cmake.zip", "zip", "cmake-1", zipBytes(t, map[string]string{"other/x": "x"}))
	err := Provision(context.Background(), d, []pins.Tool{good, bad}, []string{"cmake", "ninja"}, &recordProgress{})
	if err == nil || !strings.Contains(err.Error(), "cmake") {
		t.Fatalf("err = %v, want an error naming cmake", err)
	}
	if fetch.MarkerMatches(toolDir(d, "cmake"), bad.SHA256) {
		t.Error("the failed tool has a marker")
	}
}

func TestProvisionCancelled(t *testing.T) {
	d := testDir(t)
	tool := seed(t, d, "ninja", "1", "ninja-win.zip", "zip", "", zipBytes(t, map[string]string{"ninja.exe": "ninja"}))
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if err := Provision(ctx, d, []pins.Tool{tool}, []string{"ninja"}, &recordProgress{}); err == nil {
		t.Fatal("a cancelled context gave no error")
	}
}
