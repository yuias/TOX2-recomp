//go:build windows

package toolchain

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

// yvals14_44 and yvals14_52 imitate the parts of yvals_core.h that matter: the
// 14.44 file has a second __clang_major__ comparison, with a lower number, that
// an unanchored search would find first.
const yvals14_44 = `#if defined(__CUDACC__) || (defined(__clang__) && __clang_major__ < 16)
#error CUDA
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#if _MSC_VER < 1944
_EMIT_STL_ERROR(STL1001, "Unexpected compiler version, expected MSVC 19.44 or newer.")
#endif
#elif defined(__clang__)
#if __clang_major__ < 19 // Clang 19
_EMIT_STL_ERROR(STL1000, "Unexpected compiler version, expected Clang 19.0.0 or newer.")
#endif
#endif
`

const yvals14_52 = "#ifdef __clang__\r\n#if __clang_major__ < 22\r\n" +
	"_EMIT_STL_ERROR(STL1000, \"Unexpected compiler version, expected Clang 22.0.0 or newer.\")\r\n#endif\r\n#endif\r\n"

func writeFile(t *testing.T, name, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(name), 0o777); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(name, []byte(content), 0o666); err != nil {
		t.Fatal(err)
	}
}

// fakeVS describes one fixture installation.
type fakeVS struct {
	tools   string // content of Microsoft.VCToolsVersion.default.txt
	redist  string // content of Microsoft.VCRedistVersion.default.txt
	yvals   string
	redists map[string]string // redist version -> CRT directory name
}

func (v fakeVS) build(t *testing.T) string {
	t.Helper()
	root := filepath.Join(t.TempDir(), "VS")
	buildDir := filepath.Join(root, "VC", "Auxiliary", "Build")
	writeFile(t, filepath.Join(buildDir, "Microsoft.VCToolsVersion.default.txt"), v.tools)
	if v.redist != "" {
		writeFile(t, filepath.Join(buildDir, "Microsoft.VCRedistVersion.default.txt"), v.redist)
	}
	writeFile(t, filepath.Join(root, "VC", "Tools", "MSVC", strings.TrimSpace(v.tools), "include", "yvals_core.h"), v.yvals)
	for ver, crt := range v.redists {
		for _, dll := range crtDLLNames {
			writeFile(t, filepath.Join(root, "VC", "Redist", "MSVC", ver, "x64", crt, dll), "dll")
		}
	}
	return root
}

// fakeKits builds a Windows Kits tree with the given versions. A version in
// complete gets every file the check looks for; any other gets only ucrt.
func fakeKits(t *testing.T, complete []string, partial ...string) string {
	t.Helper()
	root := filepath.Join(t.TempDir(), "Kits")
	for _, v := range complete {
		writeFile(t, filepath.Join(root, "Include", v, "um", "windows.h"), "x")
		writeFile(t, filepath.Join(root, "Include", v, "ucrt", "stdio.h"), "x")
		writeFile(t, filepath.Join(root, "Lib", v, "um", "x64", "kernel32.lib"), "x")
		writeFile(t, filepath.Join(root, "Lib", v, "ucrt", "x64", "ucrt.lib"), "x")
	}
	for _, v := range partial {
		writeFile(t, filepath.Join(root, "Include", v, "ucrt", "stdio.h"), "x")
		writeFile(t, filepath.Join(root, "Lib", v, "ucrt", "x64", "ucrt.lib"), "x")
	}
	return root
}

func vswhereJSON(t *testing.T, paths ...string) []byte {
	t.Helper()
	var list []map[string]any
	for _, p := range paths {
		list = append(list, map[string]any{"installationPath": p, "isComplete": true})
	}
	data, err := json.Marshal(list)
	if err != nil {
		t.Fatal(err)
	}
	return data
}

func fixed(data []byte) func() ([]byte, error)  { return func() ([]byte, error) { return data, nil } }
func kitsAt(root string) func() (string, error) { return func() (string, error) { return root, nil } }

func TestVswhereArgs(t *testing.T) {
	want := []string{
		"-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
		"-version", "[18.0,19.0)", "-format", "json", "-utf8", "-sort",
	}
	if !slices.Equal(vswhereArgs, want) {
		t.Errorf("vswhere arguments = %q, want %q", vswhereArgs, want)
	}
}

func TestVswhereParse(t *testing.T) {
	data := []byte(`[
  {"instanceId": "a", "installationPath": "C:\\VS\\broken", "isComplete": false,
   "description": "Tools for developers – from the start"},
  {"instanceId": "b", "installationPath": "C:\\VS\\18\\Professional", "isComplete": true,
   "description": "Werkzeuge für Entwickler – 日本語"},
  {"instanceId": "c", "installationPath": "C:\\VS\\2022\\Professional", "isComplete": true}
]`)
	got, err := parseVswhere(data)
	if err != nil {
		t.Fatal(err)
	}
	var paths []string
	for _, g := range got {
		paths = append(paths, g.InstallationPath)
	}
	want := []string{`C:\VS\18\Professional`, `C:\VS\2022\Professional`}
	if !slices.Equal(paths, want) {
		t.Errorf("instances = %q, want %q (the incomplete one skipped, order kept)", paths, want)
	}

	if got, err := parseVswhere([]byte("[]")); err != nil || len(got) != 0 {
		t.Errorf("empty list: %v, %v", got, err)
	}
	if got, err := parseVswhere(nil); err != nil || len(got) != 0 {
		t.Errorf("no output: %v, %v", got, err)
	}
	if _, err := parseVswhere([]byte("{")); err == nil {
		t.Error("malformed JSON was accepted")
	}
}

func TestToolsVersionTrim(t *testing.T) {
	dir := t.TempDir()
	for name, content := range map[string]string{
		"none": "14.52.37025",
		"crlf": "14.44.35207\r\n",
		"lf":   "14.44.35207\n",
	} {
		file := filepath.Join(dir, name+".txt")
		writeFile(t, file, content)
		got, err := readVersionFile(file)
		if want := strings.TrimSpace(content); err != nil || got != want {
			t.Errorf("%s: got %q, %v; want %q", name, got, err, want)
		}
	}
	for name, content := range map[string]string{
		"traversal": `..\..\evil`,
		"empty":     "",
		"two":       "14.52",
		"letters":   "v145",
	} {
		file := filepath.Join(dir, name+".txt")
		writeFile(t, file, content)
		if got, err := readVersionFile(file); err == nil {
			t.Errorf("%s: %q was accepted", name, got)
		}
	}
}

func TestClangFloor(t *testing.T) {
	for _, c := range []struct {
		name, header string
		want         int
		ok           bool
	}{
		{"14.44 takes the line before STL1000, not the CUDA line", yvals14_44, 19, true},
		{"14.52 with CRLF", yvals14_52, 22, true},
		{"no STL1000 line", "#if __clang_major__ < 5\n", 0, false},
		{"STL1000 without a clang line before it", "#if 1\n_EMIT_STL_ERROR(STL1000, \"x\")\n", 0, false},
	} {
		got, ok := clangFloor([]byte(c.header))
		if got != c.want || ok != c.ok {
			t.Errorf("%s: got %d, %v; want %d, %v", c.name, got, ok, c.want, c.ok)
		}
	}
}

func TestSDKCheck(t *testing.T) {
	t.Run("highest complete", func(t *testing.T) {
		kits := fakeKits(t, []string{"10.0.22621.0", "10.0.26100.0"}, "10.0.10240.0")
		got, ok := highestCompleteSDK(kits)
		if !ok || got != "10.0.26100.0" {
			t.Errorf("got %q, %v", got, ok)
		}
	})
	t.Run("numeric order", func(t *testing.T) {
		kits := fakeKits(t, []string{"10.0.9999.0", "10.0.22621.0"})
		if got, ok := highestCompleteSDK(kits); !ok || got != "10.0.22621.0" {
			t.Errorf("got %q, %v", got, ok)
		}
	})
	t.Run("incomplete highest is not taken", func(t *testing.T) {
		kits := fakeKits(t, []string{"10.0.22621.0"}, "10.0.26100.0")
		if got, ok := highestCompleteSDK(kits); ok {
			t.Errorf("accepted %q although the highest version is incomplete", got)
		}
	})
	t.Run("missing lib", func(t *testing.T) {
		kits := fakeKits(t, []string{"10.0.26100.0"})
		if err := os.Remove(filepath.Join(kits, "Lib", "10.0.26100.0", "um", "x64", "kernel32.lib")); err != nil {
			t.Fatal(err)
		}
		if _, ok := highestCompleteSDK(kits); ok {
			t.Error("accepted a version without kernel32.lib")
		}
	})
	t.Run("no registry value or no tree", func(t *testing.T) {
		if _, ok := highestCompleteSDK(""); ok {
			t.Error("accepted an empty root")
		}
		if _, ok := highestCompleteSDK(filepath.Join(t.TempDir(), "none")); ok {
			t.Error("accepted a missing root")
		}
	})
}

func TestRedistDirSelection(t *testing.T) {
	const crt143, crt145 = "Microsoft.VC143.CRT", "Microsoft.VC145.CRT"
	for _, c := range []struct {
		name    string
		vs      fakeVS
		wantDir string // relative to VC\Redist\MSVC; empty means unsuitable
	}{
		{
			name: "default file names a lower build with the same major.minor",
			vs: fakeVS{
				tools: "14.44.35207\r\n", redist: "14.44.35112\r\n", yvals: yvals14_44,
				redists: map[string]string{"14.42.34433": crt143, "14.44.35112": crt143, "14.52.37025": crt145},
			},
			wantDir: `14.44.35112\x64\` + crt143,
		},
		{
			name: "default file without terminator; v145 and other majors ignored",
			vs: fakeVS{
				tools: "14.52.37025", redist: "14.52.37025", yvals: yvals14_52,
				redists: map[string]string{"14.44.35112": crt143, "14.52.37025": crt145, "v145": crt145},
			},
			wantDir: `14.52.37025\x64\` + crt145,
		},
		{
			name: "default file from another major.minor: highest numeric of the same one",
			vs: fakeVS{
				tools: "14.44.35207", redist: "14.52.37025", yvals: yvals14_44,
				redists: map[string]string{"14.44.35100": crt143, "14.44.35112": crt143, "14.52.37025": crt145, "v143": crt143},
			},
			wantDir: `14.44.35112\x64\` + crt143,
		},
		{
			name: "no default file",
			vs: fakeVS{
				tools: "14.44.35207", yvals: yvals14_44,
				redists: map[string]string{"14.44.35112": crt143, "14.42.34433": crt143},
			},
			wantDir: `14.44.35112\x64\` + crt143,
		},
		{
			name: "no redist with the toolset's major.minor",
			vs: fakeVS{
				tools: "14.44.35207", redist: "14.44.35112", yvals: yvals14_44,
				redists: map[string]string{"14.42.34433": crt143, "v143": crt143},
			},
		},
	} {
		t.Run(c.name, func(t *testing.T) {
			root := c.vs.build(t)
			tools := strings.TrimSpace(c.vs.tools)
			got, ok := redistCRTDir(root, filepath.Join(root, "VC", "Auxiliary", "Build"), tools)
			if c.wantDir == "" {
				if ok {
					t.Errorf("got %q, want no directory", got)
				}
				return
			}
			if want := filepath.Join(root, "VC", "Redist", "MSVC", c.wantDir); !ok || got != want {
				t.Errorf("got %q, %v; want %q", got, ok, want)
			}
		})
	}

	t.Run("two CRT directories in the named version fall through", func(t *testing.T) {
		vs := fakeVS{
			tools: "14.44.35207", redist: "14.44.35112", yvals: yvals14_44,
			redists: map[string]string{"14.44.35112": crt143, "14.44.35100": crt143},
		}
		root := vs.build(t)
		writeFile(t, filepath.Join(root, "VC", "Redist", "MSVC", "14.44.35112", "x64", "Microsoft.VC142.CRT", "msvcp140.dll"), "dll")
		got, ok := redistCRTDir(root, filepath.Join(root, "VC", "Auxiliary", "Build"), "14.44.35207")
		if want := filepath.Join(root, "VC", "Redist", "MSVC", "14.44.35100", "x64", crt143); !ok || got != want {
			t.Errorf("got %q, %v; want %q", got, ok, want)
		}
	})
}

func TestDetectVS(t *testing.T) {
	vs := fakeVS{
		tools: "14.52.37025", redist: "14.52.37025", yvals: yvals14_52,
		redists: map[string]string{"14.52.37025": "Microsoft.VC145.CRT"},
	}
	root := vs.build(t)
	kits := fakeKits(t, []string{"10.0.26100.0"})

	t.Run("suitable", func(t *testing.T) {
		got, err := detectVS(23, fixed(vswhereJSON(t, root)), kitsAt(kits))
		if err != nil || got == nil {
			t.Fatalf("got %v, %v", got, err)
		}
		if got.Kind != "vs" {
			t.Errorf("Kind = %q", got.Kind)
		}
		want := filepath.Join(root, "VC", "Tools", "MSVC", "14.52.37025") + `\`
		if got.Env["VCToolsInstallDir"] != want || len(got.Env) != 1 {
			t.Errorf("Env = %v, want VCToolsInstallDir=%q", got.Env, want)
		}
		if len(got.CRTDLLs) != 4 {
			t.Fatalf("CRTDLLs = %v", got.CRTDLLs)
		}
		for i, dll := range got.CRTDLLs {
			if !filepath.IsAbs(dll) || filepath.Base(dll) != crtDLLNames[i] {
				t.Errorf("CRTDLLs[%d] = %q", i, dll)
			}
			if _, err := os.Stat(dll); err != nil {
				t.Error(err)
			}
		}
	})
	t.Run("floor equal to clang is accepted", func(t *testing.T) {
		if got, err := detectVS(22, fixed(vswhereJSON(t, root)), kitsAt(kits)); err != nil || got == nil {
			t.Errorf("got %v, %v", got, err)
		}
	})
	t.Run("floor above clang", func(t *testing.T) {
		if got, err := detectVS(21, fixed(vswhereJSON(t, root)), kitsAt(kits)); err != nil || got != nil {
			t.Errorf("got %v, %v; want nil, nil", got, err)
		}
	})
	t.Run("incomplete highest SDK", func(t *testing.T) {
		partial := fakeKits(t, []string{"10.0.22621.0"}, "10.0.26100.0")
		if got, err := detectVS(23, fixed(vswhereJSON(t, root)), kitsAt(partial)); err != nil || got != nil {
			t.Errorf("got %v, %v; want nil, nil", got, err)
		}
	})
	t.Run("no SDK in the registry", func(t *testing.T) {
		if got, err := detectVS(23, fixed(vswhereJSON(t, root)), kitsAt("")); err != nil || got != nil {
			t.Errorf("got %v, %v; want nil, nil", got, err)
		}
	})
	t.Run("a CRT DLL is missing", func(t *testing.T) {
		other := vs.build(t)
		if err := os.Remove(filepath.Join(other, "VC", "Redist", "MSVC", "14.52.37025", "x64", "Microsoft.VC145.CRT", "vcruntime140_1.dll")); err != nil {
			t.Fatal(err)
		}
		if got, err := detectVS(23, fixed(vswhereJSON(t, other)), kitsAt(kits)); err != nil || got != nil {
			t.Errorf("got %v, %v; want nil, nil", got, err)
		}
	})
	t.Run("only the newest instance counts", func(t *testing.T) {
		old := fakeVS{tools: "14.44.35207", yvals: yvals14_44, redists: map[string]string{"14.44.35112": "Microsoft.VC143.CRT"}}.build(t)
		bad := fakeVS{tools: "14.52.37025", yvals: yvals14_52}.build(t) // no redist files
		if got, err := detectVS(23, fixed(vswhereJSON(t, bad, old)), kitsAt(kits)); err != nil || got != nil {
			t.Errorf("got %v, %v; want nil, nil", got, err)
		}
	})
	t.Run("no instance", func(t *testing.T) {
		if got, err := detectVS(23, fixed([]byte("[]")), kitsAt(kits)); err != nil || got != nil {
			t.Errorf("got %v, %v; want nil, nil", got, err)
		}
	})
	t.Run("vswhere fails", func(t *testing.T) {
		boom := errors.New("boom")
		if _, err := detectVS(23, func() ([]byte, error) { return nil, boom }, kitsAt(kits)); !errors.Is(err, boom) {
			t.Errorf("err = %v", err)
		}
	})
}
