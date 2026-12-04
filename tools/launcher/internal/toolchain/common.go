// Package toolchain provides the pinned build tools of the launcher: their
// download and extraction, their paths, and the environment the build runs in.
package toolchain

import (
	"context"
	"fmt"
	"maps"
	"net/url"
	"os"
	"path"
	"path/filepath"
	"runtime"
	"slices"
	"strings"
	"sync"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// Tools holds the absolute paths of the extracted tools. Every tool is started
// by absolute path, because Go resolves a bare name on the parent's PATH.
type Tools struct {
	Clang, CMake, Ninja, Git, Python string
	// Bin lists the directories that make up the child PATH, LLVM first so that
	// CMake finds llvm-rc there.
	Bin []string
}

// MSVC describes where the C++ runtime headers, libraries and Windows SDK come
// from: an installed Visual Studio ("vs") or a sysroot made by xwin ("xwin").
type MSVC struct {
	Kind      string
	Env       map[string]string // added to the child environment
	CMakeArgs []string          // added to the configure command
	CRTDLLs   []string          // absolute paths of the C++ runtime DLLs to ship next to the exe
}

// toolDirs maps a pin name to its directory below <work>/tools when the two
// differ.
var toolDirs = map[string]string{"mingit": "git"}

func toolDir(d workdir.Dir, name string) string {
	if dir, ok := toolDirs[name]; ok {
		name = dir
	}
	return filepath.Join(d.Tools(), name)
}

// Paths returns the fixed locations of the tools below <work>/tools.
func Paths(d workdir.Dir) Tools {
	exe := ""
	if runtime.GOOS == "windows" {
		exe = ".exe"
	}
	llvm := filepath.Join(toolDir(d, "llvm"), "bin")
	cmake := filepath.Join(toolDir(d, "cmake"), "bin")
	ninja := toolDir(d, "ninja")
	python := toolDir(d, "python")
	gitCmd := filepath.Join(toolDir(d, "mingit"), "cmd")
	return Tools{
		Clang:  filepath.Join(llvm, "clang"+exe),
		CMake:  filepath.Join(cmake, "cmake"+exe),
		Ninja:  filepath.Join(ninja, "ninja"+exe),
		Git:    filepath.Join(gitCmd, "git"+exe),
		Python: filepath.Join(python, "python"+exe),
		Bin:    []string{llvm, cmake, ninja, python, gitCmd},
	}
}

// maxParallelDownloads is the number of tools downloaded and unpacked at once.
const maxParallelDownloads = 4

// Provision downloads the named tools into <work>/downloads and extracts them
// below <work>/tools, at most maxParallelDownloads at a time. A tool whose
// directory already holds the marker of its pinned archive is skipped without a
// request. The download progress of all tools is shown as one summed line.
func Provision(ctx context.Context, d workdir.Dir, tools []pins.Tool, names []string, p ui.Progress) error {
	type job struct {
		tool    pins.Tool
		archive string
		dir     string
	}
	var jobs []job
	var total int64
	seen := map[string]bool{}
	for _, name := range names {
		if seen[name] {
			continue
		}
		seen[name] = true
		t, err := pins.Find(tools, name)
		if err != nil {
			return err
		}
		dir := toolDir(d, t.Name)
		if t.Format != "file" && fetch.MarkerMatches(dir, t.SHA256) {
			continue
		}
		file, err := archiveName(t)
		if err != nil {
			return err
		}
		jobs = append(jobs, job{t, filepath.Join(d.Downloads(), file), dir})
		total += t.Size
	}
	if len(jobs) == 0 {
		return nil
	}

	var pending []string
	for _, j := range jobs {
		pending = append(pending, j.tool.Name)
	}
	p.Step("Downloading and unpacking " + strings.Join(pending, ", "))
	defer p.Done()

	parent := ctx
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	sum := &sumProgress{p: p, total: total, done: make([]int64, len(jobs))}
	sem := make(chan struct{}, maxParallelDownloads)
	var wg sync.WaitGroup
	var once sync.Once
	var firstErr error
	for i, j := range jobs {
		wg.Add(1)
		go func() {
			defer wg.Done()
			select {
			case sem <- struct{}{}:
				defer func() { <-sem }()
			case <-ctx.Done():
				return
			}
			if err := provisionOne(ctx, d, j.tool, j.archive, j.dir, sum, i); err != nil {
				once.Do(func() {
					firstErr = err
					cancel()
				})
			}
		}()
	}
	wg.Wait()
	if firstErr != nil {
		return firstErr
	}
	return parent.Err()
}

func provisionOne(ctx context.Context, d workdir.Dir, t pins.Tool, archive, dir string, sum *sumProgress, i int) error {
	err := fetch.Download(ctx, t.URL, archive, fetch.Pin{SHA256: t.SHA256, Size: t.Size}, sumTransfer{sum, i})
	if err != nil {
		return fmt.Errorf("download %s: %w", t.Name, err)
	}
	// A download that was already complete reports no bytes.
	sum.set(i, t.Size)
	if t.Format == "file" {
		return nil
	}
	if err := fetch.Extract(archive, dir, t.Format, t.Strip); err != nil {
		return fmt.Errorf("unpack %s: %w", t.Name, err)
	}
	if t.Name == "python" {
		if err := writePythonPth(d, t.Version); err != nil {
			return err
		}
	}
	// The marker goes last, so a tool that was interrupted while unpacking or
	// configuring is done again.
	return fetch.WriteMarker(dir, t.SHA256)
}

// archiveName is the name the download is stored under: the last segment of the
// URL path.
func archiveName(t pins.Tool) (string, error) {
	u, err := url.Parse(t.URL)
	if err != nil {
		return "", fmt.Errorf("tool %s: %w", t.Name, err)
	}
	name := path.Base(u.Path)
	if name == "." || name == "/" || strings.ContainsAny(name, `\:`) {
		return "", fmt.Errorf("tool %s: the URL %s does not end in a file name", t.Name, u.Redacted())
	}
	return name, nil
}

// sumProgress combines the byte counts of parallel downloads into one line. The
// caller does this because ui.Progress does not tell transfers apart.
type sumProgress struct {
	mu    sync.Mutex
	p     ui.Progress
	total int64
	done  []int64
}

// set records the byte count of transfer i and reports the sum. The report is
// made under the lock so the sums arrive in order.
func (s *sumProgress) set(i int, done int64) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.done[i] = done
	var sum int64
	for _, n := range s.done {
		sum += n
	}
	s.p.Bytes(sum, s.total)
}

// sumTransfer is the ui.Progress that one download reports to. It forwards only
// byte counts; the step heading belongs to Provision.
type sumTransfer struct {
	s *sumProgress
	i int
}

func (t sumTransfer) Step(string)         {}
func (t sumTransfer) Bytes(done, _ int64) { t.s.set(t.i, done) }
func (t sumTransfer) Count(int, int)      {}
func (t sumTransfer) Warn(msg string)     { t.s.p.Warn(msg) }
func (t sumTransfer) Done()               {}

// Prefixes and names of the parent's environment variables that change what a
// build finds or produces: compiler and flag overrides, CMake, vcpkg and
// repository settings, git, and the Visual Studio and Windows SDK locations of
// a developer shell. Matching ignores case, as Windows does.
var (
	droppedPrefixes = []string{"PYTHON", "CMAKE_", "VCPKG_", "TOX2_", "NINJA_", "GIT_", "VSCMD_", "WINDOWSSDK"}
	droppedNames    = []string{
		"CC", "CXX", "CFLAGS", "CXXFLAGS", "LDFLAGS", "INCLUDE", "LIB", "LIBPATH", "VULKAN_SDK",
		"VCTOOLSINSTALLDIR", "VCINSTALLDIR", "EXTERNAL_INCLUDE", "LINK", "_LINK_",
		"VCTOOLSREDISTDIR", "VCTOOLSVERSION", "VSINSTALLDIR", "DEVENVDIR", "UNIVERSALCRTSDKDIR", "UCRTVERSION",
		"CL", "_CL_",
	}
)

func dropped(upper string) bool {
	if slices.Contains(droppedNames, upper) {
		return true
	}
	for _, prefix := range droppedPrefixes {
		if strings.HasPrefix(upper, prefix) {
			return true
		}
	}
	return false
}

// ChildEnv builds the environment of every child process: a copy of the
// parent's environment without the variables that change the build, with PATH,
// TEMP and TMP and the git configuration replaced. SystemRoot, ProgramFiles(x86),
// ComSpec and the proxy variables are kept because Windows tools and clang's
// Visual Studio lookup need them.
//
// extra holds the variables the caller adds: VULKAN_SDK, the MSVC.Env of the
// Visual Studio path and NINJA_STATUS. They win over everything else.
func ChildEnv(d workdir.Dir, t Tools, extra map[string]string) []string {
	type entry struct{ name, value string }
	set := map[string]entry{} // by upper-case name
	put := func(name, value string) { set[strings.ToUpper(name)] = entry{name, value} }

	pathDirs := slices.Clone(t.Bin)
	if root := os.Getenv("SystemRoot"); root != "" {
		pathDirs = append(pathDirs, filepath.Join(root, "System32"), root, filepath.Join(root, "System32", "Wbem"))
	}
	put("PATH", strings.Join(pathDirs, string(os.PathListSeparator)))
	// The default TEMP lies under the user profile, which may hold non-ASCII text.
	put("TEMP", d.Tmp())
	put("TMP", d.Tmp())
	put("GIT_CONFIG_NOSYSTEM", "1")
	put("GIT_CONFIG_GLOBAL", d.GitConfig())
	for _, name := range slices.Sorted(maps.Keys(extra)) {
		put(name, extra[name])
	}

	var env []string
	for _, kv := range os.Environ() {
		// An entry such as "=C:=..." has an equals sign in its name; it starts
		// at the second character.
		eq := strings.Index(kv[min(1, len(kv)):], "=")
		if eq < 0 {
			continue
		}
		name := kv[:eq+1]
		upper := strings.ToUpper(name)
		if _, replaced := set[upper]; replaced || dropped(upper) {
			continue
		}
		env = append(env, kv)
	}
	for _, key := range slices.Sorted(maps.Keys(set)) {
		env = append(env, set[key].name+"="+set[key].value)
	}
	return env
}
