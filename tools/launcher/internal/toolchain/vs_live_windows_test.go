//go:build live

package toolchain

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// helloPrint needs the C++23 <print> header, so it fails to compile or link
// when the STL, the SDK or the CRT import libraries are not found.
const helloPrint = `#include <print>
int main() { std::println("hello {}", 42); }
`

// TestLiveVSHello detects the installed Visual Studio and compiles and links a
// C++26 program with the pinned clang, using only the environment that DetectVS
// returns.
func TestLiveVSHello(t *testing.T) {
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
	if seedDir != "" {
		llvm, err := pins.Find(tools, "llvm")
		if err != nil {
			t.Fatal(err)
		}
		file, err := archiveName(llvm)
		if err != nil {
			t.Fatal(err)
		}
		if err := copyFile(filepath.Join(seedDir, file), filepath.Join(d.Downloads(), file)); err != nil {
			t.Logf("seed: %v", err)
		}
	}
	if err := Provision(context.Background(), d, tools, []string{"llvm"}, ui.NewConsoleProgress(os.Stdout)); err != nil {
		t.Fatal(err)
	}

	msvc, err := DetectVS(23)
	if err != nil {
		t.Fatal(err)
	}
	if msvc == nil {
		t.Fatal("DetectVS found no suitable Visual Studio")
	}
	t.Logf("Kind=%s Env=%v CRTDLLs=%v", msvc.Kind, msvc.Env, msvc.CRTDLLs)
	if msvc.Kind != "vs" {
		t.Errorf("Kind = %q, want vs", msvc.Kind)
	}
	if got := msvc.Env["VCToolsInstallDir"]; !strings.HasSuffix(got, `14.52.37025\`) {
		t.Errorf("VCToolsInstallDir = %q, want a path ending in 14.52.37025\\", got)
	}
	if len(msvc.CRTDLLs) != 4 {
		t.Errorf("CRTDLLs has %d entries, want 4", len(msvc.CRTDLLs))
	}
	for _, dll := range msvc.CRTDLLs {
		if _, err := os.Stat(dll); err != nil {
			t.Error(err)
		}
	}

	paths := Paths(d)
	env := ChildEnv(d, paths, msvc.Env)
	src := filepath.Join(d.Tmp(), "hello.cpp")
	exe := filepath.Join(d.Tmp(), "hello.exe")
	if err := os.WriteFile(src, []byte(helloPrint), 0o666); err != nil {
		t.Fatal(err)
	}
	// clang.exe in g++ driver mode is clang++, which the archive may not contain
	// as a separate file.
	if _, err := runTool(t, d.Tmp(), env, paths.Clang, "--driver-mode=g++", "-v", "-std=c++26", "-O2", "-fuse-ld=lld",
		src, "-o", exe); err != nil {
		t.Fatal(err)
	}
	out, err := runTool(t, d.Tmp(), env, exe)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(out, "hello 42") {
		t.Errorf("hello.exe printed %q", out)
	}
}
