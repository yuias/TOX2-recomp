package toolchain

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"

	"golang.org/x/sys/windows/registry"
)

// vswhereArgs selects the Visual Studio instances that can compile the project.
// The range is [18.0,19.0) because the game is untested against the STL of
// VS 2022. -utf8 keeps non-ASCII text in the JSON intact whatever the console
// code page is, and -sort puts the newest instance first.
var vswhereArgs = []string{
	"-products", "*",
	"-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
	"-version", "[18.0,19.0)",
	"-format", "json", "-utf8", "-sort",
}

// crtDLLNames are the C++ runtime DLLs that tox2_game.exe imports. They are
// copied next to the exe because running the redistributable installer would be
// a system-wide install.
var crtDLLNames = []string{"msvcp140.dll", "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll"}

// DetectVS looks for an installed Visual Studio that compiles the project with
// the pinned clang and returns the settings of the "vs" path. It returns nil, nil
// when there is none, and the caller then takes the xwin path. An error means
// that vswhere failed or its output was unusable.
//
// clangMajor is the major version of the pinned clang. Only the newest instance
// that vswhere reports is considered, because clang picks an instance by its
// own rule and the toolset is pinned through VCToolsInstallDir.
func DetectVS(clangMajor int) (*MSVC, error) {
	return detectVS(clangMajor, runVswhere, readKitsRoot)
}

func detectVS(clangMajor int, vswhere func() ([]byte, error), kitsRoot func() (string, error)) (*MSVC, error) {
	data, err := vswhere()
	if err != nil {
		return nil, err
	}
	instances, err := parseVswhere(data)
	if err != nil {
		return nil, err
	}
	if len(instances) == 0 {
		return nil, nil
	}
	root := instances[0].InstallationPath

	// The toolset clang compiles with is the one this file names.
	build := filepath.Join(root, "VC", "Auxiliary", "Build")
	tools, err := readVersionFile(filepath.Join(build, "Microsoft.VCToolsVersion.default.txt"))
	if err != nil {
		return nil, nil
	}
	toolsDir := filepath.Join(root, "VC", "Tools", "MSVC", tools)

	header, err := os.ReadFile(filepath.Join(toolsDir, "include", "yvals_core.h"))
	if err != nil {
		return nil, nil
	}
	if floor, ok := clangFloor(header); !ok || floor > clangMajor {
		return nil, nil
	}

	kits, err := kitsRoot()
	if err != nil {
		return nil, err
	}
	if _, ok := highestCompleteSDK(kits); !ok {
		return nil, nil
	}

	crtDir, ok := redistCRTDir(root, build, tools)
	if !ok {
		return nil, nil
	}
	dlls := make([]string, len(crtDLLNames))
	for i, name := range crtDLLNames {
		dlls[i] = filepath.Join(crtDir, name)
		if info, err := os.Stat(dlls[i]); err != nil || !info.Mode().IsRegular() {
			return nil, nil
		}
	}
	return &MSVC{
		Kind: "vs",
		// The trailing backslash matches what vcvars sets.
		Env:     map[string]string{"VCToolsInstallDir": toolsDir + string(filepath.Separator)},
		CRTDLLs: dlls,
	}, nil
}

// runVswhere returns the JSON that vswhere prints, or nothing when the Visual
// Studio Installer is not present.
func runVswhere() ([]byte, error) {
	programFiles := os.Getenv("ProgramFiles(x86)")
	if programFiles == "" {
		return nil, nil
	}
	exe := filepath.Join(programFiles, "Microsoft Visual Studio", "Installer", "vswhere.exe")
	if _, err := os.Stat(exe); errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()
	out, err := exec.CommandContext(ctx, exe, vswhereArgs...).Output()
	if err != nil {
		return nil, fmt.Errorf("run vswhere: %w", err)
	}
	return out, nil
}

// vsInstance holds the vswhere fields the launcher reads.
type vsInstance struct {
	InstallationPath string `json:"installationPath"`
	IsComplete       *bool  `json:"isComplete"`
}

// parseVswhere returns the complete instances in the order vswhere printed
// them. An instance whose installation is not complete (an interrupted install
// or update) is skipped.
func parseVswhere(data []byte) ([]vsInstance, error) {
	if len(bytes.TrimSpace(data)) == 0 {
		return nil, nil
	}
	var all []vsInstance
	if err := json.Unmarshal(data, &all); err != nil {
		return nil, fmt.Errorf("parse vswhere output: %w", err)
	}
	var complete []vsInstance
	for _, inst := range all {
		if inst.IsComplete != nil && !*inst.IsComplete {
			continue
		}
		if !filepath.IsAbs(inst.InstallationPath) {
			continue
		}
		complete = append(complete, inst)
	}
	return complete, nil
}

// readVersionFile reads a one-line version file. VS 18 writes no line
// terminator and VS 2022 writes CRLF, so surrounding whitespace is trimmed. The
// value becomes part of a path and an environment variable, so anything but
// three dotted numbers is refused.
func readVersionFile(file string) (string, error) {
	data, err := os.ReadFile(file)
	if err != nil {
		return "", err
	}
	v := strings.TrimSpace(string(data))
	if _, ok := parseVersion(v, 3); !ok {
		return "", fmt.Errorf("%s: %q is not a version", file, v)
	}
	return v, nil
}

// parseVersion splits a dotted version of exactly n decimal numbers.
func parseVersion(v string, n int) ([]int, bool) {
	fields := strings.Split(v, ".")
	if len(fields) != n {
		return nil, false
	}
	nums := make([]int, n)
	for i, f := range fields {
		if f == "" || strings.Trim(f, "0123456789") != "" {
			return nil, false
		}
		num, err := strconv.Atoi(f)
		if err != nil {
			return nil, false
		}
		nums[i] = num
	}
	return nums, true
}

var clangFloorLine = regexp.MustCompile(`^\s*#\s*if\s+__clang_major__\s*<\s*(\d+)\b`)

// stlVersionLine marks the error the STL raises for a clang that is too old.
const stlVersionLine = "_EMIT_STL_ERROR(STL1000"

// clangFloor returns the oldest clang major version the STL accepts, read from
// the "#if __clang_major__ < N" line directly before the STL1000 error. A plain
// search for __clang_major__ is not enough: STL 14.44 has another comparison
// (for CUDA) with a lower number.
func clangFloor(header []byte) (int, bool) {
	var prev string
	sc := bufio.NewScanner(bytes.NewReader(header))
	sc.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	for sc.Scan() {
		line := sc.Text()
		if strings.Contains(line, stlVersionLine) {
			if m := clangFloorLine.FindStringSubmatch(prev); m != nil {
				n, err := strconv.Atoi(m[1])
				return n, err == nil
			}
		}
		prev = line
	}
	return 0, false
}

// highestCompleteSDK returns the highest Windows 10 SDK version below kitsRoot
// and whether it has every file the build links against. Only the highest
// version counts, because that is the one clang picks; whether clang skips an
// incomplete highest version is not known, so such an installation is refused.
func highestCompleteSDK(kitsRoot string) (string, bool) {
	if kitsRoot == "" {
		return "", false
	}
	entries, err := os.ReadDir(filepath.Join(kitsRoot, "Include"))
	if err != nil {
		return "", false
	}
	var best string
	var bestNums []int
	for _, e := range entries {
		nums, ok := parseVersion(e.Name(), 4)
		if !ok || !e.IsDir() {
			continue
		}
		if bestNums == nil || slices.Compare(nums, bestNums) > 0 {
			best, bestNums = e.Name(), nums
		}
	}
	if best == "" {
		return "", false
	}
	for _, rel := range []string{
		filepath.Join("Include", best, "um", "windows.h"),
		filepath.Join("Include", best, "ucrt", "stdio.h"),
		filepath.Join("Lib", best, "um", "x64", "kernel32.lib"),
		filepath.Join("Lib", best, "ucrt", "x64", "ucrt.lib"),
	} {
		if info, err := os.Stat(filepath.Join(kitsRoot, rel)); err != nil || !info.Mode().IsRegular() {
			return "", false
		}
	}
	return best, true
}

// redistCRTDir returns the directory with the C++ runtime DLLs that belong to
// the toolset. The redist version can differ from the tools version in the
// build part (14.44.35112 against 14.44.35207), so the version named by
// Microsoft.VCRedistVersion.default.txt is used when it has the same
// major.minor and a single CRT directory; otherwise the highest redist
// version with the same major.minor. The directory name (Microsoft.VC143.CRT,
// Microsoft.VC145.CRT) is matched, not derived. Directories such as v145 hold
// installers only and are ignored.
func redistCRTDir(installPath, buildDir, tools string) (string, bool) {
	toolsNums, _ := parseVersion(tools, 3)
	sameToolset := func(v string) bool {
		nums, ok := parseVersion(v, 3)
		return ok && nums[0] == toolsNums[0] && nums[1] == toolsNums[1]
	}
	redistRoot := filepath.Join(installPath, "VC", "Redist", "MSVC")

	if v, err := readVersionFile(filepath.Join(buildDir, "Microsoft.VCRedistVersion.default.txt")); err == nil && sameToolset(v) {
		if dir, ok := singleCRTDir(filepath.Join(redistRoot, v, "x64")); ok {
			return dir, true
		}
	}

	entries, err := os.ReadDir(redistRoot)
	if err != nil {
		return "", false
	}
	var versions []string
	for _, e := range entries {
		if e.IsDir() && sameToolset(e.Name()) {
			versions = append(versions, e.Name())
		}
	}
	slices.SortFunc(versions, func(a, b string) int {
		na, _ := parseVersion(a, 3)
		nb, _ := parseVersion(b, 3)
		return slices.Compare(nb, na)
	})
	for _, v := range versions {
		if dir, ok := singleCRTDir(filepath.Join(redistRoot, v, "x64")); ok {
			return dir, true
		}
	}
	return "", false
}

// singleCRTDir returns the Microsoft.VC*.CRT directory of x64Dir when there is
// exactly one.
func singleCRTDir(x64Dir string) (string, bool) {
	entries, err := os.ReadDir(x64Dir)
	if err != nil {
		return "", false
	}
	var found []string
	for _, e := range entries {
		if match, _ := path.Match("Microsoft.VC*.CRT", e.Name()); match && e.IsDir() {
			found = append(found, e.Name())
		}
	}
	if len(found) != 1 {
		return "", false
	}
	return filepath.Join(x64Dir, found[0]), true
}

// readKitsRoot returns KitsRoot10 from the 64-bit registry view, the key clang
// reads to find the Windows SDK. A missing key gives an empty string.
func readKitsRoot() (string, error) {
	key, err := registry.OpenKey(registry.LOCAL_MACHINE, `SOFTWARE\Microsoft\Windows Kits\Installed Roots`,
		registry.QUERY_VALUE|registry.WOW64_64KEY)
	if errors.Is(err, registry.ErrNotExist) {
		return "", nil
	}
	if err != nil {
		return "", fmt.Errorf("open the Windows Kits registry key: %w", err)
	}
	defer key.Close()
	root, _, err := key.GetStringValue("KitsRoot10")
	if errors.Is(err, registry.ErrNotExist) {
		return "", nil
	}
	if err != nil {
		return "", fmt.Errorf("read KitsRoot10: %w", err)
	}
	return root, nil
}
