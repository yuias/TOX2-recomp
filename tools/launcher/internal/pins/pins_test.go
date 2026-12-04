package pins

import (
	"bytes"
	"flag"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

var update = flag.Bool("update", false, "rewrite the embedded target.json copy from config/target.json")

const repoTargetPath = "../../../../config/target.json"

func TestTargetJSONMatchesRepo(t *testing.T) {
	repo, err := os.ReadFile(filepath.FromSlash(repoTargetPath))
	if err != nil {
		t.Fatal(err)
	}
	if *update {
		if err := os.WriteFile("target.json", repo, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	local, err := os.ReadFile("target.json")
	if err != nil {
		t.Fatalf("%v (run: go test ./internal/pins -run TestTargetJSONMatchesRepo -update)", err)
	}
	if !bytes.Equal(local, repo) {
		t.Fatal("internal/pins/target.json differs from config/target.json; " +
			"run: go test ./internal/pins -run TestTargetJSONMatchesRepo -update")
	}
}

func TestLoadTarget(t *testing.T) {
	got, err := LoadTarget()
	if err != nil {
		t.Fatal(err)
	}
	repo, err := os.ReadFile(filepath.FromSlash(repoTargetPath))
	if err != nil {
		t.Fatal(err)
	}
	want, err := ParseTarget(repo)
	if err != nil {
		t.Fatal(err)
	}
	if got != want {
		t.Fatalf("LoadTarget() = %+v, want %+v", got, want)
	}
	if got.TitleID != "BLJS10188" || got.EbootBin.Size <= 0 || got.Pup.Size <= 0 {
		t.Fatalf("unexpected target: %+v", got)
	}
}

func TestParseTarget(t *testing.T) {
	sum := strings.Repeat("ab", 32)
	ok := `{"title_id":"X","eboot_bin":{"size":1,"sha256":"` + sum + `"},` +
		`"pup":{"size":2,"sha256":"` + strings.ToUpper(sum) + `"},"other":{"size":9}}`
	got, err := ParseTarget([]byte(ok))
	if err != nil {
		t.Fatal(err)
	}
	want := Target{TitleID: "X", EbootBin: FilePin{1, sum}, Pup: FilePin{2, sum}}
	if got != want {
		t.Fatalf("got %+v, want %+v", got, want)
	}
	// CRLF line endings must not change the result.
	crlf := strings.ReplaceAll(strings.Replace(ok, ",", ",\n", -1), "\n", "\r\n")
	if got2, err := ParseTarget([]byte(crlf)); err != nil || got2 != want {
		t.Fatalf("CRLF input: %+v, %v", got2, err)
	}

	bad := map[string]string{
		"not json":      `{`,
		"no title":      `{"eboot_bin":{"size":1,"sha256":"` + sum + `"},"pup":{"size":1,"sha256":"` + sum + `"}}`,
		"missing pup":   `{"title_id":"X","eboot_bin":{"size":1,"sha256":"` + sum + `"}}`,
		"short hash":    `{"title_id":"X","eboot_bin":{"size":1,"sha256":"ab"},"pup":{"size":1,"sha256":"` + sum + `"}}`,
		"non-hex hash":  `{"title_id":"X","eboot_bin":{"size":1,"sha256":"` + strings.Repeat("zz", 32) + `"},"pup":{"size":1,"sha256":"` + sum + `"}}`,
		"zero size":     `{"title_id":"X","eboot_bin":{"size":0,"sha256":"` + sum + `"},"pup":{"size":1,"sha256":"` + sum + `"}}`,
		"negative size": `{"title_id":"X","eboot_bin":{"size":1,"sha256":"` + sum + `"},"pup":{"size":-1,"sha256":"` + sum + `"}}`,
	}
	for name, in := range bad {
		if _, err := ParseTarget([]byte(in)); err == nil {
			t.Errorf("%s: expected an error", name)
		}
	}
}
