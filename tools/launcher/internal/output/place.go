package output

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"sort"
	"strings"

	"tox2-recomp/tools/launcher/internal/ui"
)

// manifestName lists the files the launcher placed in bin/, one relative path
// per line with forward slashes. Only files in the previous manifest are ever
// deleted by a later run.
const manifestName = ".launcher-files"

// ffmpegStems are the FFmpeg libraries the runtime loads (cmake/Media.cmake).
// The DLL names carry a major version that changes with the pinned build, so
// each stem is matched by a pattern.
var ffmpegStems = []string{"avutil", "swresample", "swscale", "avcodec"}

// checkImports verifies the placed bin directory. It is a variable so tests
// that place fake executables can replace it.
var checkImports = func(binDir string) error {
	root := os.Getenv("SystemRoot")
	if root == "" {
		return errors.New("SystemRoot is not set, so the system DLL directory is unknown")
	}
	return VerifyImports(binDir, []string{filepath.Join(root, "System32")})
}

// placement is one file to copy: its source path and its name relative to bin/.
type placement struct {
	src string
	rel string
}

// Place copies the built game from the work directory's checkout src into
// <gameDir>/tox2-pvp/bin, writes config.json when it is absent and records the
// placed files in .launcher-files. image is the file name of the disc image in
// gameDir the game reads, or empty when gameDir is the disc folder. crtDLLs
// are absolute paths of the C++ runtime DLLs to copy next to the exe. hddDir goes into a new config.json and
// is otherwise never touched. The returned warnings are for the final summary.
//
// Every source is checked and the exe and DLLs already in place are probed for
// writing before anything is changed, so a running game leaves the old
// version untouched. Each file is then written as <name>.tmp and renamed.
func Place(src, gameDir, image, hddDir string, crtDLLs []string, p ui.Progress) (warnings []string, err error) {
	if !filepath.IsAbs(hddDir) {
		return nil, fmt.Errorf("the save data directory %q is not an absolute path", hddDir)
	}
	files, err := collectFiles(src, crtDLLs)
	if err != nil {
		return nil, err
	}
	binDir := filepath.Join(gameDir, "tox2-pvp", "bin")

	oldManifest, err := readManifest(filepath.Join(binDir, manifestName))
	if err != nil {
		return nil, err
	}
	newSet := make(map[string]bool, len(files))
	for _, f := range files {
		newSet[strings.ToLower(f.rel)] = true
	}
	var stale []string
	for _, rel := range oldManifest {
		if !newSet[strings.ToLower(rel)] {
			stale = append(stale, rel)
		}
	}

	// Probe before the first write. A loaded exe or DLL cannot be replaced or
	// deleted on Windows, and finding that out halfway would leave a mix of
	// old and new files.
	for _, rel := range append(append([]string{}, manifestRels(files)...), stale...) {
		if err := probeWritable(filepath.Join(binDir, filepath.FromSlash(rel))); err != nil {
			return nil, err
		}
	}

	p.Step("Placing the game in " + filepath.Join(gameDir, "tox2-pvp"))
	defer p.Done()

	var total int64
	for _, f := range files {
		info, err := os.Stat(f.src)
		if err != nil {
			return nil, err
		}
		total += info.Size()
	}
	var done int64
	staged := make([]string, 0, len(files))
	cleanup := func() {
		for _, tmp := range staged {
			os.Remove(tmp)
		}
	}
	for _, f := range files {
		dst := filepath.Join(binDir, filepath.FromSlash(f.rel))
		if err := os.MkdirAll(filepath.Dir(dst), 0o777); err != nil {
			cleanup()
			return nil, err
		}
		staged = append(staged, dst+".tmp")
		if err := copyFile(f.src, dst+".tmp", func(n int64) {
			done += n
			p.Bytes(done, total)
		}); err != nil {
			cleanup()
			return nil, fmt.Errorf("copy %s: %w", f.rel, err)
		}
	}
	for i, f := range files {
		dst := filepath.Join(binDir, filepath.FromSlash(f.rel))
		if err := os.Rename(staged[i], dst); err != nil {
			cleanup()
			return nil, fmt.Errorf("replace %s: %w", f.rel, err)
		}
		staged[i] = ""
	}

	// A stale file that cannot be deleted stays in the manifest, so the next
	// run tries again instead of orphaning it.
	kept := manifestRels(files)
	for _, rel := range stale {
		file := filepath.Join(binDir, filepath.FromSlash(rel))
		if err := os.Remove(file); err != nil && !errors.Is(err, fs.ErrNotExist) {
			warnings = append(warnings, fmt.Sprintf("Could not delete the file %s that this version no longer uses (%v).", file, err))
			kept = append(kept, rel)
			continue
		}
		removeEmptyParents(binDir, filepath.Dir(file))
	}
	if err := writeManifest(filepath.Join(binDir, manifestName), kept); err != nil {
		return warnings, err
	}

	notice, err := writeConfig(filepath.Join(binDir, "config.json"), image, hddDir)
	if err != nil {
		return warnings, err
	}
	if notice != "" {
		warnings = append(warnings, notice)
	}

	if err := checkImports(binDir); err != nil {
		return warnings, err
	}
	return warnings, nil
}

// manifestRels returns the sorted relative names of files.
func manifestRels(files []placement) []string {
	rels := make([]string, len(files))
	for i, f := range files {
		rels[i] = f.rel
	}
	sort.Strings(rels)
	return rels
}

// collectFiles builds the copy list and checks that every source
// exists. The names are relative to bin/ with forward slashes.
func collectFiles(src string, crtDLLs []string) ([]placement, error) {
	buildBin := filepath.Join(src, "build", "release", "bin")
	inputs := filepath.Join(src, "generated", "inputs")

	files := []placement{{filepath.Join(buildBin, "tox2_game.exe"), "tox2_game.exe"}}
	for _, stem := range ffmpegStems {
		matches, err := filepath.Glob(filepath.Join(buildBin, stem+"-*.dll"))
		if err != nil {
			return nil, err
		}
		if len(matches) != 1 {
			return nil, fmt.Errorf("expected one %s-*.dll in %s, found %d", stem, buildBin, len(matches))
		}
		files = append(files, placement{matches[0], filepath.Base(matches[0])})
	}
	for _, dll := range crtDLLs {
		files = append(files, placement{dll, filepath.Base(dll)})
	}
	for _, name := range []string{"EBOOT.elf", "libsre.reloc.elf", "SCE-PS3-SR-R-JPN.TTF"} {
		files = append(files, placement{filepath.Join(inputs, name), name})
	}
	for _, name := range []string{"LICENSE.txt", "FFMPEG-NOTICE.txt"} {
		files = append(files, placement{filepath.Join(buildBin, "licenses", "ffmpeg", name), "licenses/ffmpeg/" + name})
	}
	// The list of side-marker reads that PvP mode overrides; the game reads it next to the exe.
	files = append(files, placement{filepath.Join(src, "tools", "pvp", "pvp-pad-sites.txt"), "pvp-pad-sites.txt"})
	files = append(files,
		placement{filepath.Join(src, "LICENSE"), "licenses/LICENSE"},
		placement{filepath.Join(src, "THIRD_PARTY_NOTICES.md"), "licenses/THIRD_PARTY_NOTICES.md"})

	seen := make(map[string]bool, len(files))
	for _, f := range files {
		key := strings.ToLower(f.rel)
		if seen[key] {
			return nil, fmt.Errorf("two files would be placed as %s", f.rel)
		}
		seen[key] = true
		if key == "config.json" || key == manifestName {
			return nil, fmt.Errorf("%s is reserved and cannot be a placed file", f.rel)
		}
		info, err := os.Stat(f.src)
		if err != nil {
			return nil, fmt.Errorf("the build output is incomplete: %w", err)
		}
		if !info.Mode().IsRegular() {
			return nil, fmt.Errorf("the build output is incomplete: %s is not a regular file", f.src)
		}
	}
	return files, nil
}

// probeWritable fails when an existing file cannot be opened for writing,
// which on Windows is the case while the game has it loaded. A missing file is
// the normal first-run state.
func probeWritable(file string) error {
	f, err := os.OpenFile(file, os.O_WRONLY, 0)
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	if err != nil {
		return fmt.Errorf("%s cannot be replaced (%v). If the game is running, close it and run the launcher again.", file, err)
	}
	return f.Close()
}

// copyFile copies src to dst, reporting the bytes of each chunk to progress.
func copyFile(src, dst string, progress func(n int64)) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.Create(dst)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, io.TeeReader(in, countWriter(progress))); err != nil {
		out.Close()
		return err
	}
	return out.Close()
}

type countWriter func(n int64)

func (c countWriter) Write(b []byte) (int, error) {
	c(int64(len(b)))
	return len(b), nil
}

// readManifest returns the relative names listed in a previous run's
// manifest. A missing file is an empty list. Names that are absolute, climb
// out of bin/ or name the player's config.json are ignored, so a damaged
// manifest cannot make the launcher delete anything else.
func readManifest(file string) ([]string, error) {
	f, err := os.Open(file)
	if errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	defer f.Close()
	var rels []string
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		line := strings.TrimSpace(sc.Text())
		// fs.ValidPath treats a backslash as an ordinary character, so a
		// Windows absolute path would pass it.
		if line == "" || strings.ContainsAny(line, `\:`) || !fs.ValidPath(line) || line == "." ||
			line == "config.json" || line == manifestName {
			continue
		}
		rels = append(rels, path.Clean(line))
	}
	return rels, sc.Err()
}

func writeManifest(file string, rels []string) error {
	sort.Strings(rels)
	return writeFileAtomic(file, []byte(strings.Join(rels, "\n")+"\n"))
}

// removeEmptyParents removes dir and its parents up to, but not including,
// root while they are empty. os.Remove refuses a directory with content, which
// is what stops the loop.
func removeEmptyParents(root, dir string) {
	for dir != root && strings.HasPrefix(dir, root) {
		if os.Remove(dir) != nil {
			return
		}
		dir = filepath.Dir(dir)
	}
}
