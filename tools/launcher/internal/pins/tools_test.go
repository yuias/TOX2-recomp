package pins

import (
	"regexp"
	"runtime"
	"strings"
	"testing"
)

func TestPinsComplete(t *testing.T) {
	if runtime.GOOS != "windows" {
		t.Skip("only Windows has tool pins so far")
	}
	tools, err := Tools()
	if err != nil {
		t.Fatal(err)
	}
	hex64 := regexp.MustCompile(`^[0-9a-f]{64}$`)
	names := map[string]bool{}
	for _, tool := range tools {
		names[tool.Name] = true
		if !hex64.MatchString(tool.SHA256) {
			t.Errorf("%s: sha256 %q is not 64 hex digits", tool.Name, tool.SHA256)
		}
		if tool.Size <= 0 {
			t.Errorf("%s: size %d is not positive", tool.Name, tool.Size)
		}
		if !strings.HasPrefix(tool.URL, "https://") {
			t.Errorf("%s: url %q is not https", tool.Name, tool.URL)
		}
		if tool.Version == "" || tool.Format == "" {
			t.Errorf("%s: version or format is empty", tool.Name)
		}
		for _, e := range tool.Embedded {
			if !hex64.MatchString(e.SHA256) || e.Size <= 0 {
				t.Errorf("%s: embedded %s is incomplete", tool.Name, e.Name)
			}
		}
	}
	for _, want := range []string{"llvm", "cmake", "ninja", "mingit", "python", "xwin", "vs-channel-manifest", "vc-crt-redist", "vulkan-sdk"} {
		if !names[want] {
			t.Errorf("no pin named %s", want)
		}
	}
}

func TestParseToolsRejectsBadPins(t *testing.T) {
	good := `{"name":"a","version":"1","url":"https://example.com/a.zip","sha256":"` + strings.Repeat("ab", 32) +
		`","size":5,"format":"zip"}`
	if _, err := parseTools([]byte("[" + good + "]")); err != nil {
		t.Fatalf("good pin refused: %v", err)
	}
	bad := map[string]string{
		"http":            strings.Replace(good, "https://", "http://", 1),
		"upper-case hash": strings.Replace(good, "ab", "AB", 1),
		"short hash":      strings.Replace(good, strings.Repeat("ab", 32), "abcd", 1),
		"zero size":       strings.Replace(good, `"size":5`, `"size":0`, 1),
		"format":          strings.Replace(good, `"zip"`, `"rar"`, 1),
		"unknown key":     strings.Replace(good, `"size":5`, `"size":5,"extra":1`, 1),
	}
	for name, pin := range bad {
		if _, err := parseTools([]byte("[" + pin + "]")); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
	if _, err := parseTools([]byte("[" + good + "," + good + "]")); err == nil {
		t.Error("repeated name accepted")
	}
}

func TestFind(t *testing.T) {
	tools := []Tool{{Name: "a"}, {Name: "b", Version: "2"}}
	got, err := Find(tools, "b")
	if err != nil || got.Version != "2" {
		t.Fatalf("Find(b) = %+v, %v", got, err)
	}
	if _, err := Find(tools, "c"); err == nil {
		t.Fatal("Find(c) succeeded")
	}
}
