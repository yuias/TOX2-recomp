package pins

import (
	"bytes"
	"flag"
	"os"
	"path/filepath"
	"slices"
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

func TestLoadTargets(t *testing.T) {
	got, err := LoadTargets()
	if err != nil {
		t.Fatal(err)
	}
	if ids := TitleIDs(got); ids != "BLJS10188 and BLUS31397" {
		t.Errorf("title IDs: %s", ids)
	}
	for _, target := range got {
		if target.Title == "" || target.EbootBin.Size <= 0 || target.Pup.Size <= 0 {
			t.Errorf("unexpected target: %+v", target)
		}
	}
}

func TestParseTargets(t *testing.T) {
	sum := strings.Repeat("ab", 32)
	eboot := `"eboot_bin":{"size":1,"sha256":"` + sum + `"}`
	pup := `"pup":{"size":2,"sha256":"` + strings.ToUpper(sum) + `"}`
	ok := `{"targets":[{"title_id":"X","title":"T",` + eboot + `},{"title_id":"Y",` + eboot + `}],` + pup + `,"other":{"size":9}}`
	want := []Target{
		{TitleID: "X", Title: "T", EbootBin: FilePin{1, sum}, Pup: FilePin{2, sum}},
		{TitleID: "Y", EbootBin: FilePin{1, sum}, Pup: FilePin{2, sum}},
	}
	if got, err := ParseTargets([]byte(ok)); err != nil || !slices.Equal(got, want) {
		t.Fatalf("got %+v, %v, want %+v", got, err, want)
	}
	// CRLF line endings must not change the result.
	crlf := strings.ReplaceAll(ok, ",", ",\r\n")
	if got, err := ParseTargets([]byte(crlf)); err != nil || !slices.Equal(got, want) {
		t.Fatalf("CRLF input: %+v, %v", got, err)
	}

	one := func(eboot, pup string) string { return `{"targets":[{"title_id":"X",` + eboot + `}],` + pup + `}` }
	bad := map[string]string{
		"not json":      `{`,
		"no targets":    `{` + pup + `}`,
		"no title":      `{"targets":[{` + eboot + `}],` + pup + `}`,
		"missing pup":   `{"targets":[{"title_id":"X",` + eboot + `}]}`,
		"short hash":    one(`"eboot_bin":{"size":1,"sha256":"ab"}`, pup),
		"non-hex hash":  one(`"eboot_bin":{"size":1,"sha256":"`+strings.Repeat("zz", 32)+`"}`, pup),
		"zero size":     one(`"eboot_bin":{"size":0,"sha256":"`+sum+`"}`, pup),
		"negative size": one(eboot, `"pup":{"size":-1,"sha256":"`+sum+`"}`),
	}
	for name, in := range bad {
		if _, err := ParseTargets([]byte(in)); err == nil {
			t.Errorf("%s: expected an error", name)
		}
	}
}
