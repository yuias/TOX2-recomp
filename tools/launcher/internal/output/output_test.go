package output

import (
	"bytes"
	"crypto/sha256"
	"encoding/json"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"testing"
)

type nopProgress struct{}

func (nopProgress) Step(string)      {}
func (nopProgress) Bytes(_, _ int64) {}
func (nopProgress) Count(_, _ int)   {}
func (nopProgress) Warn(string)      {}
func (nopProgress) Done()            {}

// tree describes a synthetic build checkout and the C++ runtime DLLs.
type tree struct {
	src     string
	crtDLLs []string
}

// writeFile creates path with content, making its directory.
func writeFile(t *testing.T, path, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o777); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(content), 0o666); err != nil {
		t.Fatal(err)
	}
}

// newTree builds a checkout with fake files. Their content names them, so a
// test can tell which version was placed. avcodec is the file name of the
// FFmpeg decoder DLL, which changes with the major version.
func newTree(t *testing.T, avcodec, version string) tree {
	t.Helper()
	root := t.TempDir()
	src := filepath.Join(root, "src")
	bin := filepath.Join(src, "build", "release", "bin")
	writeFile(t, filepath.Join(bin, "tox2_game.exe"), "exe "+version)
	for _, name := range []string{"avutil-61.dll", "swresample-7.dll", "swscale-10.dll"} {
		writeFile(t, filepath.Join(bin, name), name+" "+version)
	}
	writeFile(t, filepath.Join(bin, avcodec), avcodec+" "+version)
	writeFile(t, filepath.Join(bin, "tox2_decrypt.exe"), "decrypt")
	writeFile(t, filepath.Join(bin, "licenses", "ffmpeg", "LICENSE.txt"), "ffmpeg licence")
	writeFile(t, filepath.Join(bin, "licenses", "ffmpeg", "FFMPEG-NOTICE.txt"), "ffmpeg notice")
	for _, name := range []string{"EBOOT.elf", "libsre.reloc.elf", "SCE-PS3-SR-R-JPN.TTF"} {
		writeFile(t, filepath.Join(src, "generated", "inputs", name), name+" "+version)
	}
	writeFile(t, filepath.Join(src, "generated", "inputs", "libsre.prx"), "not placed")
	writeFile(t, filepath.Join(src, "LICENSE"), "licence")
	writeFile(t, filepath.Join(src, "tools", "pvp", "pvp-pad-sites.txt"), "sites")
	writeFile(t, filepath.Join(src, "THIRD_PARTY_NOTICES.md"), "notices")

	var crt []string
	for _, name := range []string{"msvcp140.dll", "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll"} {
		path := filepath.Join(root, "redist", name)
		writeFile(t, path, name)
		crt = append(crt, path)
	}
	return tree{src: src, crtDLLs: crt}
}

// stubImports replaces the PE import check, which fake files cannot pass.
func stubImports(t *testing.T) {
	t.Helper()
	old := checkImports
	checkImports = func(string) error { return nil }
	t.Cleanup(func() { checkImports = old })
}

// listTree returns the files below dir as sorted slash-separated relative
// paths.
func listTree(t *testing.T, dir string) []string {
	t.Helper()
	var out []string
	err := filepath.WalkDir(dir, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if !d.IsDir() {
			rel, _ := filepath.Rel(dir, p)
			out = append(out, filepath.ToSlash(rel))
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	sort.Strings(out)
	return out
}

// snapshot maps every file below dir to the SHA-256 of its content.
func snapshot(t *testing.T, dir string) map[string][32]byte {
	t.Helper()
	out := map[string][32]byte{}
	for _, rel := range listTree(t, dir) {
		data, err := os.ReadFile(filepath.Join(dir, filepath.FromSlash(rel)))
		if err != nil {
			t.Fatal(err)
		}
		out[rel] = sha256.Sum256(data)
	}
	return out
}

func place(t *testing.T, tr tree, gameDir, hddDir string) []string {
	t.Helper()
	warnings, err := Place(tr.src, gameDir, "", hddDir, tr.crtDLLs, nopProgress{})
	if err != nil {
		t.Fatalf("Place: %v", err)
	}
	return warnings
}

var placedFiles = []string{
	".launcher-files",
	"EBOOT.elf",
	"SCE-PS3-SR-R-JPN.TTF",
	"avcodec-63.dll",
	"avutil-61.dll",
	"config.json",
	"libsre.reloc.elf",
	"licenses/LICENSE",
	"licenses/THIRD_PARTY_NOTICES.md",
	"licenses/ffmpeg/FFMPEG-NOTICE.txt",
	"licenses/ffmpeg/LICENSE.txt",
	"msvcp140.dll",
	"msvcp140_atomic_wait.dll",
	"pvp-pad-sites.txt",
	"swresample-7.dll",
	"swscale-10.dll",
	"tox2_game.exe",
	"vcruntime140.dll",
	"vcruntime140_1.dll",
}

func TestFreshPlacement(t *testing.T) {
	stubImports(t)
	tr := newTree(t, "avcodec-63.dll", "v1")
	gameDir := t.TempDir()
	hddDir := filepath.Join(t.TempDir(), "tox2", "hdd")

	if w := place(t, tr, gameDir, hddDir); len(w) != 0 {
		t.Errorf("warnings on a fresh placement: %v", w)
	}

	bin := filepath.Join(gameDir, "tox2-pvp", "bin")
	if got := listTree(t, filepath.Join(gameDir, "tox2-pvp")); !equal(got, prefixed("bin/", placedFiles)) {
		t.Errorf("tree = %v\nwant   %v", got, prefixed("bin/", placedFiles))
	}
	want := "{\n" +
		"  \"game_dir\": \"../..\",\n" +
		"  \"elf\": \"EBOOT.elf\",\n" +
		"  \"libsre\": \"libsre.reloc.elf\",\n" +
		"  \"hdd_dir\": " + jsonString(t, filepath.ToSlash(hddDir)) + ",\n" +
		"  \"shader_cache\": \"../shader_cache\",\n" +
		"  \"multi_pad\": true\n" +
		"}\n"
	if got := readFile(t, filepath.Join(bin, "config.json")); got != want {
		t.Errorf("config.json:\n%s\nwant:\n%s", got, want)
	}
	manifest := readFile(t, filepath.Join(bin, ".launcher-files"))
	if strings.Contains(manifest, "config.json") || strings.Contains(manifest, ".launcher-files") {
		t.Errorf("manifest lists files the launcher does not own:\n%s", manifest)
	}
	if lines := strings.Count(manifest, "\n"); lines != len(placedFiles)-2 {
		t.Errorf("manifest has %d lines, want %d:\n%s", lines, len(placedFiles)-2, manifest)
	}
	if got := readFile(t, filepath.Join(bin, "tox2_game.exe")); got != "exe v1" {
		t.Errorf("tox2_game.exe = %q", got)
	}
	if _, err := os.Stat(hddDir); !os.IsNotExist(err) {
		t.Errorf("the hdd directory was created by the launcher: %v", err)
	}
}

func TestConfigHddDirUTF8(t *testing.T) {
	stubImports(t)
	tr := newTree(t, "avcodec-63.dll", "v1")
	gameDir := t.TempDir()
	hddDir := filepath.Join(t.TempDir(), "テイルズ dir", "tox2", "hdd")

	place(t, tr, gameDir, hddDir)

	raw, err := os.ReadFile(filepath.Join(gameDir, "tox2-pvp", "bin", "config.json"))
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Contains(raw, []byte("テイルズ dir/tox2/hdd")) {
		t.Errorf("hdd_dir is not written as unescaped UTF-8 with forward slashes:\n%s", raw)
	}
	if bytes.Contains(raw, []byte(`\u`)) || bytes.Contains(raw, []byte(`\\`)) {
		t.Errorf("config.json holds escapes:\n%s", raw)
	}
	var parsed map[string]any
	if err := json.Unmarshal(raw, &parsed); err != nil {
		t.Fatal(err)
	}
	if parsed["multi_pad"] != true {
		t.Errorf("multi_pad is %v, want true", parsed["multi_pad"])
	}
	if got := filepath.FromSlash(parsed["hdd_dir"].(string)); got != hddDir {
		t.Errorf("hdd_dir parses back to %q, want %q", got, hddDir)
	}
}

func TestHddDirFromLocalAppData(t *testing.T) {
	base := t.TempDir()
	t.Setenv("LOCALAPPDATA", base)
	got, err := HddDir()
	if err != nil {
		t.Fatal(err)
	}
	if want := filepath.Join(base, "tox2-pvp", "hdd"); got != want {
		t.Errorf("HddDir = %q, want %q", got, want)
	}

	t.Setenv("LOCALAPPDATA", "")
	if _, err := HddDir(); err == nil {
		t.Error("an unset LOCALAPPDATA gave no error")
	}
	t.Setenv("LOCALAPPDATA", filepath.Join("relative", "dir"))
	if _, err := HddDir(); err == nil {
		t.Error("a relative LOCALAPPDATA gave no error")
	}
}

func TestPlaceRejectsRelativeHddDir(t *testing.T) {
	stubImports(t)
	tr := newTree(t, "avcodec-63.dll", "v1")
	gameDir := t.TempDir()
	if _, err := Place(tr.src, gameDir, "", "hdd", tr.crtDLLs, nopProgress{}); err == nil {
		t.Fatal("a relative hddDir was accepted")
	}
	if _, err := os.Stat(filepath.Join(gameDir, "tox2-pvp")); !os.IsNotExist(err) {
		t.Errorf("tox2 was created before the argument was checked: %v", err)
	}
}

func TestRerunKeepsConfigAndSaves(t *testing.T) {
	stubImports(t)
	tr := newTree(t, "avcodec-63.dll", "v1")
	gameDir := t.TempDir()
	hddDir := filepath.Join(t.TempDir(), "tox2", "hdd")
	writeFile(t, filepath.Join(hddDir, "dev_hdd0", "game", "save.bin"), "save")
	writeFile(t, filepath.Join(gameDir, "tox2-pvp", "shader_cache", "pipelines.bin"), "cache")

	place(t, tr, gameDir, hddDir)
	// The player's file has an extra key and different formatting. The game
	// rewrites config.json for settings, so extra keys are normal.
	configPath := filepath.Join(gameDir, "tox2-pvp", "bin", "config.json")
	custom := readFile(t, configPath)
	custom = strings.Replace(custom, "{\n", "{\n  \"frame_limit\": 30,\n", 1)
	writeFile(t, configPath, custom)

	hddBefore := snapshot(t, hddDir)
	cacheBefore := snapshot(t, filepath.Join(gameDir, "tox2-pvp", "shader_cache"))
	newer := newTree(t, "avcodec-63.dll", "v2")
	if w := place(t, newer, gameDir, hddDir); len(w) != 0 {
		t.Errorf("an extra key in config.json produced warnings: %v", w)
	}

	if got := readFile(t, configPath); got != custom {
		t.Errorf("config.json changed:\n%s\nwant:\n%s", got, custom)
	}
	if !sameSnapshot(hddBefore, snapshot(t, hddDir)) {
		t.Error("the hdd directory changed")
	}
	if !sameSnapshot(cacheBefore, snapshot(t, filepath.Join(gameDir, "tox2-pvp", "shader_cache"))) {
		t.Error("the shader cache changed")
	}
	if got := readFile(t, filepath.Join(gameDir, "tox2-pvp", "bin", "tox2_game.exe")); got != "exe v2" {
		t.Errorf("the exe was not updated: %q", got)
	}
}

func TestExistingConfigNoticeNamesKeys(t *testing.T) {
	stubImports(t)
	tr := newTree(t, "avcodec-63.dll", "v1")
	gameDir := t.TempDir()
	hddDir := filepath.Join(t.TempDir(), "hdd")
	configPath := filepath.Join(gameDir, "tox2-pvp", "bin", "config.json")
	old := `{"game_dir": "../..", "elf": "other.elf", "hdd_dir": "../hdd"}`
	writeFile(t, configPath, old)

	warnings := place(t, tr, gameDir, hddDir)

	if readFile(t, configPath) != old {
		t.Error("an existing config.json was modified")
	}
	if len(warnings) != 1 {
		t.Fatalf("warnings = %v, want one line", warnings)
	}
	for _, key := range []string{"elf", "libsre (missing)", "hdd_dir", "shader_cache (missing)"} {
		if !strings.Contains(warnings[0], key) {
			t.Errorf("notice %q does not name %q", warnings[0], key)
		}
	}
	if strings.Contains(warnings[0], "game_dir") {
		t.Errorf("notice names a matching key: %q", warnings[0])
	}
}

func TestStaleDllRemoved(t *testing.T) {
	stubImports(t)
	gameDir := t.TempDir()
	hddDir := filepath.Join(t.TempDir(), "hdd")
	place(t, newTree(t, "avcodec-62.dll", "v1"), gameDir, hddDir)
	bin := filepath.Join(gameDir, "tox2-pvp", "bin")
	if _, err := os.Stat(filepath.Join(bin, "avcodec-62.dll")); err != nil {
		t.Fatal(err)
	}

	place(t, newTree(t, "avcodec-63.dll", "v2"), gameDir, hddDir)

	if _, err := os.Stat(filepath.Join(bin, "avcodec-62.dll")); !os.IsNotExist(err) {
		t.Errorf("the old FFmpeg DLL is still there: %v", err)
	}
	if got := readFile(t, filepath.Join(bin, "avcodec-63.dll")); !strings.HasSuffix(got, "v2") {
		t.Errorf("avcodec-63.dll = %q", got)
	}
	if strings.Contains(readFile(t, filepath.Join(bin, ".launcher-files")), "avcodec-62") {
		t.Error("the manifest still lists the removed DLL")
	}
}

func TestFilesOutsideManifestKept(t *testing.T) {
	stubImports(t)
	gameDir := t.TempDir()
	hddDir := filepath.Join(t.TempDir(), "hdd")
	place(t, newTree(t, "avcodec-62.dll", "v1"), gameDir, hddDir)

	bin := filepath.Join(gameDir, "tox2-pvp", "bin")
	// Same name pattern as a placed DLL, but not in the manifest.
	writeFile(t, filepath.Join(bin, "avcodec-59.dll"), "player")
	writeFile(t, filepath.Join(bin, "mods", "extra.dll"), "player")
	writeFile(t, filepath.Join(gameDir, "tox2-pvp", "notes.txt"), "player")
	outside := filepath.Join(gameDir, "outside.txt")
	writeFile(t, outside, "player")
	// A damaged manifest must not reach outside bin/.
	manifest := filepath.Join(bin, ".launcher-files")
	writeFile(t, manifest, readFile(t, manifest)+"../../outside.txt\nconfig.json\n"+outside+"\n")

	place(t, newTree(t, "avcodec-63.dll", "v2"), gameDir, hddDir)

	for _, p := range []string{
		filepath.Join(bin, "avcodec-59.dll"), filepath.Join(bin, "mods", "extra.dll"),
		filepath.Join(gameDir, "tox2-pvp", "notes.txt"), outside, filepath.Join(bin, "config.json"),
	} {
		if _, err := os.Stat(p); err != nil {
			t.Errorf("%s was deleted: %v", p, err)
		}
	}
	if _, err := os.Stat(filepath.Join(bin, "avcodec-62.dll")); !os.IsNotExist(err) {
		t.Error("the manifest-listed DLL was kept")
	}
}

func TestJapaneseGameDir(t *testing.T) {
	stubImports(t)
	tr := newTree(t, "avcodec-63.dll", "v1")
	gameDir := filepath.Join(t.TempDir(), "テイルズ ゲーム BLJS10188")
	if err := os.MkdirAll(gameDir, 0o777); err != nil {
		t.Fatal(err)
	}

	place(t, tr, gameDir, filepath.Join(t.TempDir(), "hdd"))

	if got := listTree(t, filepath.Join(gameDir, "tox2-pvp")); !equal(got, prefixed("bin/", placedFiles)) {
		t.Errorf("tree = %v", got)
	}
}

func TestExeInUseFails(t *testing.T) {
	stubImports(t)
	gameDir := t.TempDir()
	hddDir := filepath.Join(t.TempDir(), "hdd")
	place(t, newTree(t, "avcodec-63.dll", "v1"), gameDir, hddDir)
	bin := filepath.Join(gameDir, "tox2-pvp", "bin")
	before := snapshot(t, bin)

	unlock := lockForRun(t, filepath.Join(bin, "tox2_game.exe"))
	defer unlock()
	_, err := Place(newTree(t, "avcodec-63.dll", "v2").src, gameDir, "", hddDir, newTree(t, "avcodec-63.dll", "v2").crtDLLs, nopProgress{})
	if err == nil {
		t.Fatal("placing over a running exe succeeded")
	}
	if !strings.Contains(err.Error(), "tox2_game.exe") || !strings.Contains(err.Error(), "close it") {
		t.Errorf("error does not name the exe and the remedy: %v", err)
	}
	if !sameSnapshot(before, snapshot(t, bin)) {
		t.Errorf("the old version was touched: %v", listTree(t, bin))
	}
}

func TestIncompleteBuildLeavesOldVersion(t *testing.T) {
	stubImports(t)
	gameDir := t.TempDir()
	hddDir := filepath.Join(t.TempDir(), "hdd")
	place(t, newTree(t, "avcodec-63.dll", "v1"), gameDir, hddDir)
	bin := filepath.Join(gameDir, "tox2-pvp", "bin")
	before := snapshot(t, bin)

	broken := newTree(t, "avcodec-63.dll", "v2")
	if err := os.Remove(filepath.Join(broken.src, "generated", "inputs", "EBOOT.elf")); err != nil {
		t.Fatal(err)
	}
	if _, err := Place(broken.src, gameDir, "", hddDir, broken.crtDLLs, nopProgress{}); err == nil {
		t.Fatal("an incomplete build output was placed")
	}
	if !sameSnapshot(before, snapshot(t, bin)) {
		t.Error("the old version was touched")
	}
}

// testBinary copies the running test executable, a real PE file on Windows,
// into dir.
func testBinary(t *testing.T, dir string) {
	t.Helper()
	if runtime.GOOS != "windows" {
		t.Skip("the import check reads PE files; the test binary is one on Windows only")
	}
	exe, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	in, err := os.Open(exe)
	if err != nil {
		t.Fatal(err)
	}
	defer in.Close()
	out, err := os.Create(filepath.Join(dir, "test.exe"))
	if err != nil {
		t.Fatal(err)
	}
	defer out.Close()
	if _, err := io.Copy(out, in); err != nil {
		t.Fatal(err)
	}
}

func TestVerifyImportsMissing(t *testing.T) {
	bin := t.TempDir()
	testBinary(t, bin)
	err := VerifyImports(bin, nil)
	if err == nil {
		t.Fatal("no error with empty systemDirs")
	}
	if !strings.Contains(err.Error(), "kernel32.dll") {
		t.Errorf("error does not name kernel32.dll: %v", err)
	}
}

func TestVerifyImportsOK(t *testing.T) {
	bin := t.TempDir()
	testBinary(t, bin)
	system32 := filepath.Join(os.Getenv("SystemRoot"), "System32")
	if err := VerifyImports(bin, []string{system32}); err != nil {
		t.Fatal(err)
	}
}

func TestVerifyImportsFindsLocalDLL(t *testing.T) {
	bin := t.TempDir()
	testBinary(t, bin)
	// A copy of the test binary named like the DLL it imports stands in for a
	// DLL placed next to the exe. Its own import is the same name, so the
	// whole closure resolves inside bin; the match ignores case.
	data, err := os.ReadFile(filepath.Join(bin, "test.exe"))
	if err != nil {
		t.Fatal(err)
	}
	writeFile(t, filepath.Join(bin, "KERNEL32.DLL"), string(data))
	err = VerifyImports(bin, nil)
	if err != nil && strings.Contains(err.Error(), "kernel32.dll") {
		t.Errorf("kernel32.dll next to the exe is reported missing: %v", err)
	}
}

func TestIsAPISet(t *testing.T) {
	for _, name := range []string{"api-ms-win-crt-runtime-l1-1-0.dll", "ext-ms-win-ntuser-window-l1-1-0.dll"} {
		if !isAPISet(name) {
			t.Errorf("%s is not recognised as an API set", name)
		}
	}
	for _, name := range []string{"kernel32.dll", "msvcp140.dll", "ucrtbase.dll"} {
		if isAPISet(name) {
			t.Errorf("%s is recognised as an API set", name)
		}
	}
}

func equal(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

func prefixed(prefix string, names []string) []string {
	out := make([]string, len(names))
	for i, n := range names {
		out[i] = prefix + n
	}
	sort.Strings(out)
	return out
}

func sameSnapshot(a, b map[string][32]byte) bool {
	if len(a) != len(b) {
		return false
	}
	for k, v := range a {
		if b[k] != v {
			return false
		}
	}
	return true
}

func readFile(t *testing.T, path string) string {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return string(data)
}

// jsonString returns s as a JSON string literal without HTML escaping.
func jsonString(t *testing.T, s string) string {
	t.Helper()
	var buf bytes.Buffer
	enc := json.NewEncoder(&buf)
	enc.SetEscapeHTML(false)
	if err := enc.Encode(s); err != nil {
		t.Fatal(err)
	}
	return strings.TrimRight(buf.String(), "\n")
}

func TestCopySavesCopiesOnce(t *testing.T) {
	base := t.TempDir()
	from := filepath.Join(base, "tox2", "hdd")
	writeFile(t, filepath.Join(from, "home", "SAVE0", "DATA"), "save")
	hddDir := filepath.Join(base, "tox2-pvp", "hdd")

	msg, err := CopySaves(hddDir)
	if err != nil || msg == "" {
		t.Fatalf("CopySaves = %q, %v; want a message", msg, err)
	}
	if got := readFile(t, filepath.Join(hddDir, "home", "SAVE0", "DATA")); got != "save" {
		t.Errorf("copied save holds %q", got)
	}
	// A second run leaves the PvP saves alone.
	writeFile(t, filepath.Join(from, "home", "SAVE0", "DATA"), "newer")
	if msg, err := CopySaves(hddDir); err != nil || msg != "" {
		t.Errorf("second CopySaves = %q, %v; want nothing", msg, err)
	}
	if got := readFile(t, filepath.Join(hddDir, "home", "SAVE0", "DATA")); got != "save" {
		t.Errorf("second run changed the PvP save to %q", got)
	}
}

func TestCopySavesWithoutNormalSaves(t *testing.T) {
	hddDir := filepath.Join(t.TempDir(), "tox2-pvp", "hdd")
	if msg, err := CopySaves(hddDir); err != nil || msg != "" {
		t.Errorf("CopySaves = %q, %v; want nothing", msg, err)
	}
}

func TestConfigPointsAtTheDiscImage(t *testing.T) {
	text, err := renderConfig(configKeys("Tales of Xillia 2 (Japan).iso", "C:/hdd"))
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(text), `"game_dir": "../../Tales of Xillia 2 (Japan).iso",`) {
		t.Errorf("config.json:\n%s", text)
	}
}
