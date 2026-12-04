// Command notices writes THIRD_PARTY_NOTICES.txt: the licence texts of the Go
// standard library and of every module linked into the launcher for Windows
// and macOS. Run it from the launcher module directory:
//
//	go run ./gen/notices [-o THIRD_PARTY_NOTICES.txt]
//
// It reads the module cache and needs no network when the modules are already
// downloaded. A linked module without a licence file is an error.
package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
)

// targets are the platforms the launcher is released for.
var targets = []struct{ goos, goarch string }{
	{"windows", "amd64"},
	{"darwin", "arm64"},
}

type listedPackage struct {
	Dir        string
	ImportPath string
	Standard   bool
	Module     *struct {
		Path    string
		Version string
		Main    bool
		Dir     string
		Replace *struct{ Path, Version, Dir string }
	}
	Error *struct{ Err string }
}

type module struct {
	path, version, dir string
	pkgDirs            map[string]bool
}

func main() {
	out := flag.String("o", "THIRD_PARTY_NOTICES.txt", "output file")
	flag.Parse()
	if err := run(*out); err != nil {
		fmt.Fprintf(os.Stderr, "notices: %v\n", err)
		os.Exit(1)
	}
}

func run(outPath string) error {
	if _, err := os.Stat("go.mod"); err != nil {
		return errors.New("run it from the launcher module directory (go.mod not found)")
	}
	mods := map[string]*module{}
	for _, t := range targets {
		if err := collect(t.goos, t.goarch, mods); err != nil {
			return err
		}
	}

	paths := make([]string, 0, len(mods))
	for p := range mods {
		paths = append(paths, p)
	}
	sort.Strings(paths)

	// go list leaves Dir empty for a module that is not in the cache yet; the
	// download command fills the cache, or reads it when it is complete.
	if err := resolveDirs(mods, paths); err != nil {
		return err
	}

	var b strings.Builder
	b.WriteString("Third-party notices for tox2-launcher\n")
	b.WriteString("=====================================\n\n")
	b.WriteString("This program contains the Go standard library and the modules below, linked into the\n")
	b.WriteString("Windows and macOS builds. Their licence texts follow.\n")
	for _, p := range paths {
		m := mods[p]
		files, err := licenseFiles(m)
		if err != nil {
			return err
		}
		if len(files) == 0 {
			return fmt.Errorf("module %s %s has no LICENSE, COPYING or NOTICE file", m.path, m.version)
		}
		for _, f := range files {
			text, err := readText(filepath.Join(m.dir, filepath.FromSlash(f)))
			if err != nil {
				return err
			}
			fmt.Fprintf(&b, "\n%s\n%s %s: %s\n%s\n\n%s", rule, m.path, m.version, f, rule, text)
		}
	}

	goroot, err := goEnv("GOROOT")
	if err != nil {
		return err
	}
	text, err := readText(filepath.Join(goroot, "LICENSE"))
	if err != nil {
		return fmt.Errorf("Go licence: %w", err)
	}
	fmt.Fprintf(&b, "\n%s\nGo standard library: LICENSE\n%s\n\n%s", rule, rule, text)

	return os.WriteFile(outPath, []byte(b.String()), 0o644)
}

const rule = "------------------------------------------------------------------------"

// collect adds the non-standard modules linked into the main packages of one
// target, with the directory of every package that is linked from them.
func collect(goos, goarch string, mods map[string]*module) error {
	cmd := exec.Command("go", "list", "-deps", "-json", "./...")
	cmd.Env = append(os.Environ(), "GOOS="+goos, "GOARCH="+goarch, "CGO_ENABLED=0")
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	stdout, err := cmd.Output()
	if err != nil {
		return fmt.Errorf("go list for %s/%s: %w\n%s", goos, goarch, err, stderr.String())
	}
	dec := json.NewDecoder(bytes.NewReader(stdout))
	for {
		var p listedPackage
		if err := dec.Decode(&p); errors.Is(err, io.EOF) {
			return nil
		} else if err != nil {
			return fmt.Errorf("go list for %s/%s: %w", goos, goarch, err)
		}
		if p.Error != nil {
			return fmt.Errorf("package %s: %s", p.ImportPath, p.Error.Err)
		}
		if p.Standard || p.Module == nil || p.Module.Main {
			continue
		}
		if p.Module.Replace != nil {
			return fmt.Errorf("module %s is replaced; the notices of a replacement are not handled", p.Module.Path)
		}
		m := mods[p.Module.Path]
		if m == nil {
			m = &module{path: p.Module.Path, version: p.Module.Version, dir: p.Module.Dir, pkgDirs: map[string]bool{}}
			mods[m.path] = m
		}
		m.pkgDirs[p.Dir] = true
	}
}

func resolveDirs(mods map[string]*module, paths []string) error {
	args := []string{"mod", "download", "-json"}
	for _, p := range paths {
		args = append(args, p+"@"+mods[p].version)
	}
	var stderr bytes.Buffer
	cmd := exec.Command("go", args...)
	cmd.Stderr = &stderr
	stdout, err := cmd.Output()
	if err != nil {
		return fmt.Errorf("go mod download: %w\n%s", err, stderr.String())
	}
	dec := json.NewDecoder(bytes.NewReader(stdout))
	for {
		var d struct{ Path, Dir, Error string }
		if err := dec.Decode(&d); errors.Is(err, io.EOF) {
			break
		} else if err != nil {
			return fmt.Errorf("go mod download: %w", err)
		}
		if d.Error != "" {
			return fmt.Errorf("module %s: %s", d.Path, d.Error)
		}
		if m := mods[d.Path]; m != nil {
			m.dir = d.Dir
		}
	}
	for _, p := range paths {
		if mods[p].dir == "" {
			return fmt.Errorf("module %s has no directory in the module cache", p)
		}
	}
	return nil
}

// licenseFiles returns the slash-separated paths, relative to the module root,
// of the licence files in the module root and in the directory of every linked
// package and its parents. A module may carry code under another licence in a
// subdirectory (for example a vendored hash function), so the root alone is not
// enough.
func licenseFiles(m *module) ([]string, error) {
	dirs := map[string]bool{m.dir: true}
	for d := range m.pkgDirs {
		for d != m.dir && filepath.Dir(d) != d {
			dirs[d] = true
			d = filepath.Dir(d)
		}
	}
	var found []string
	for d := range dirs {
		entries, err := os.ReadDir(d)
		if err != nil {
			return nil, err
		}
		for _, e := range entries {
			name := strings.ToUpper(e.Name())
			if e.Type()&fs.ModeType != 0 || e.IsDir() {
				continue
			}
			if !strings.HasPrefix(name, "LICENSE") && !strings.HasPrefix(name, "COPYING") && !strings.HasPrefix(name, "NOTICE") {
				continue
			}
			rel, err := filepath.Rel(m.dir, filepath.Join(d, e.Name()))
			if err != nil {
				return nil, err
			}
			found = append(found, filepath.ToSlash(rel))
		}
	}
	sort.Strings(found)
	return found, nil
}

// readText reads a licence file with LF line endings so that the output does
// not depend on how the module cache was written.
func readText(path string) (string, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return "", err
	}
	s := strings.ReplaceAll(string(data), "\r\n", "\n")
	return strings.TrimRight(s, "\n") + "\n", nil
}

func goEnv(name string) (string, error) {
	out, err := exec.Command("go", "env", name).Output()
	if err != nil {
		return "", fmt.Errorf("go env %s: %w", name, err)
	}
	return strings.TrimSpace(string(out)), nil
}
