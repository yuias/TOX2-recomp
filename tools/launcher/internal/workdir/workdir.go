// Package workdir manages the directory the launcher downloads, builds and
// keeps its progress in: where it may be, who owns it, whether the disks have
// room, and the copies of the player's input files.
package workdir

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
)

// maxPathLength is the longest absolute path the build may reach. It stays
// below the 260-character MAX_PATH because tools without long-path support
// (git without core.longpaths, tox2_decrypt.exe) fail above it.
const maxPathLength = 240

// Budget is the longest work directory path accepted: the room left by
// LongestRelPath, rounded down to a multiple of 10. At 90 the longest absolute
// path is 237 characters, below maxPathLength.
const Budget = (maxPathLength - LongestRelPath) / 10 * 10

// File names inside the work directory. The first three also mark a directory
// as one the launcher created (see checkOwned).
const (
	lockName      = "launcher.lock"
	stateName     = "state.json"
	gitConfigName = "gitconfig"
	// markerName marks a directory the launcher created. Only a directory
	// holding it (or an empty one) is used or deleted.
	markerName = ".tox2-launcher-work"
)

// Dir is a work directory. See the package documentation of the launcher for
// the layout; the accessors below name its parts.
type Dir struct{ Root string }

func (d Dir) Downloads() string            { return filepath.Join(d.Root, "downloads") }
func (d Dir) Tools() string                { return filepath.Join(d.Root, "tools") }
func (d Dir) XwinCache() string            { return filepath.Join(d.Root, "xwin-cache") }
func (d Dir) Msvc() string                 { return filepath.Join(d.Root, "msvc") }
func (d Dir) Vulkan() string               { return filepath.Join(d.Root, "vulkan") }
func (d Dir) Inputs() string               { return filepath.Join(d.Root, "inputs") }
func (d Dir) Tmp() string                  { return filepath.Join(d.Root, "tmp") }
func (d Dir) Src() string                  { return filepath.Join(d.Root, "src") }
func (d Dir) LogFile() string              { return filepath.Join(d.Root, "logs", "launcher.log") }
func (d Dir) GitConfig() string            { return filepath.Join(d.Root, gitConfigName) }
func (d Dir) statePath() string            { return filepath.Join(d.Root, stateName) }
func (d Dir) lockPath() string             { return filepath.Join(d.Root, lockName) }
func (d Dir) logsDir() string              { return filepath.Join(d.Root, "logs") }
func (d Dir) inputPath(name string) string { return filepath.Join(d.Inputs(), name) }

// Resolve returns the work directory: override when given, else the first
// default location that satisfies the path rule. A location that breaks the
// rule is a usage error naming the reason. Nothing is created.
func Resolve(override string) (Dir, error) {
	if override != "" {
		root, err := filepath.Abs(override)
		if err != nil {
			return Dir{}, fmt.Errorf("resolve --work-dir: %w", err)
		}
		if err := checkRoot(root); err != nil {
			return Dir{}, &ui.UsageError{Msg: fmt.Sprintf("--work-dir %s: %v", root, err)}
		}
		return Dir{Root: root}, nil
	}
	roots := defaultRoots()
	for _, root := range roots {
		if checkRoot(root) == nil {
			return Dir{Root: root}, nil
		}
	}
	return Dir{}, &ui.UsageError{Msg: fmt.Sprintf("no default work directory is usable (tried %s); "+
		"pass --work-dir with a short path of ASCII characters without spaces", strings.Join(roots, ", "))}
}

// checkRoot applies the path rule of the work directory: ASCII only, no
// spaces, at most Budget characters. Tools receive this path in flags, and
// some of them fail on non-ASCII text, spaces or long paths.
func checkRoot(root string) error {
	if filepath.Dir(root) == root {
		return errors.New("is a volume root; use a folder of its own")
	}
	for i := 0; i < len(root); i++ {
		switch c := root[i]; {
		case c == ' ':
			return errors.New("contains a space, which some build tools cannot handle")
		case c > 0x7e || c < 0x20:
			return errors.New("contains characters outside ASCII, which some build tools cannot handle")
		}
	}
	if len(root) > Budget {
		return fmt.Errorf("is %d characters long; the limit is %d so that build paths stay below the Windows limit",
			len(root), Budget)
	}
	return nil
}

// checkOwned refuses a directory that has content but not the launcher's
// marker file. Remove deletes the whole tree, so a --work-dir that points at a
// player's existing folder must never reach it; a name such as state.json
// could occur in any folder, so only the marker counts.
func (d Dir) checkOwned() error {
	entries, err := os.ReadDir(d.Root)
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	if err != nil {
		return fmt.Errorf("read work directory: %w", err)
	}
	if len(entries) == 0 {
		return nil
	}
	for _, e := range entries {
		if e.Name() == markerName {
			return nil
		}
	}
	return fmt.Errorf("%s is not empty and was not created by the launcher; choose another --work-dir", d.Root)
}

// Prepare creates the subdirectories that tools write to and the empty git
// configuration file that GIT_CONFIG_GLOBAL points at.
func (d Dir) Prepare() error {
	if err := d.checkOwned(); err != nil {
		return err
	}
	if err := d.claim(); err != nil {
		return err
	}
	for _, dir := range []string{d.Downloads(), d.Tools(), d.Inputs(), d.Tmp(), d.logsDir()} {
		if err := os.MkdirAll(dir, 0o777); err != nil {
			return fmt.Errorf("create work directory: %w", err)
		}
	}
	f, err := os.OpenFile(d.GitConfig(), os.O_WRONLY|os.O_CREATE, 0o666)
	if err != nil {
		return fmt.Errorf("create gitconfig: %w", err)
	}
	return f.Close()
}

// claim creates the work directory if needed and writes the marker that
// checkOwned looks for. Call it only after checkOwned accepted the directory.
func (d Dir) claim() error {
	if err := os.MkdirAll(d.Root, 0o777); err != nil {
		return fmt.Errorf("create work directory: %w", err)
	}
	if err := os.WriteFile(filepath.Join(d.Root, markerName), nil, 0o666); err != nil {
		return fmt.Errorf("mark work directory: %w", err)
	}
	return nil
}

// Remove deletes the work directory. The lock must be released first: on
// Windows an open lock file cannot be deleted. A missing directory is not an
// error.
func (d Dir) Remove() error {
	if err := d.checkOwned(); err != nil {
		return err
	}
	return os.RemoveAll(d.Root)
}

// ErrLocked means another launcher process is using the work directory.
var ErrLocked = errors.New("the work directory is in use by another launcher run")

// Lock takes the exclusive lock of the work directory, creating the directory
// if needed. The lock is the file launcher.lock holding the owner's PID. A
// lock whose process no longer exists is taken over. The returned function
// releases the lock and may be called more than once.
//
// On Windows the owner keeps the file open without delete sharing, so a second
// process cannot remove a live lock even when it cannot read the PID yet.
func (d Dir) Lock() (unlock func(), err error) {
	if err := d.checkOwned(); err != nil {
		return nil, err
	}
	if err := d.claim(); err != nil {
		return nil, err
	}
	path := d.lockPath()
	// The second pass runs after a stale lock was removed.
	for range 2 {
		f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o666)
		if err == nil {
			if _, err := fmt.Fprintf(f, "%d\n", os.Getpid()); err != nil {
				f.Close()
				os.Remove(path)
				return nil, fmt.Errorf("write lock file: %w", err)
			}
			var once sync.Once
			return func() {
				once.Do(func() {
					f.Close()
					os.Remove(path)
				})
			}, nil
		}
		if !errors.Is(err, fs.ErrExist) {
			return nil, fmt.Errorf("create lock file: %w", err)
		}
		if pid := readLockPID(path); pid > 0 && processAlive(pid) {
			return nil, fmt.Errorf("%w (process %d, %s)", ErrLocked, pid, d.Root)
		}
		if err := os.Remove(path); err != nil && !errors.Is(err, fs.ErrNotExist) {
			return nil, fmt.Errorf("%w (%s: %v)", ErrLocked, d.Root, err)
		}
	}
	return nil, fmt.Errorf("%w (%s)", ErrLocked, d.Root)
}

// readLockPID returns the PID in the lock file, or 0 when it cannot be read.
func readLockPID(path string) int {
	data, err := os.ReadFile(path)
	if err != nil {
		return 0
	}
	pid, err := strconv.Atoi(strings.TrimSpace(string(data)))
	if err != nil {
		return 0
	}
	return pid
}

// volumeInfoFunc returns an identifier of the volume that holds path and the
// bytes available to the caller on it.
type volumeInfoFunc func(path string) (id string, free uint64, err error)

// CheckFreeSpace verifies that the work volume can hold WorkPeak and the game
// directory's volume can hold OutputSize, each with a 10 % margin. When both
// are the same volume the two sizes add up, because the work directory still
// exists while the game is placed.
func (d Dir) CheckFreeSpace(gameDir string) error {
	return checkSpace(d.Root, gameDir, volumeInfo)
}

func checkSpace(workRoot, gameDir string, info volumeInfoFunc) error {
	workID, workFree, err := info(existingAncestor(workRoot))
	if err != nil {
		return fmt.Errorf("check free space of the work directory: %w", err)
	}
	gameID, gameFree, err := info(existingAncestor(gameDir))
	if err != nil {
		return fmt.Errorf("check free space of the game directory: %w", err)
	}
	withMargin := func(n int64) uint64 { return uint64(n) + uint64(n)/10 }

	if workID == gameID {
		need := withMargin(WorkPeak) + withMargin(OutputSize)
		if workFree < need {
			return fmt.Errorf("not enough free disk space on the drive that holds the work directory and the game "+
				"folder: %s needed, %s free", formatGiB(need), formatGiB(workFree))
		}
		return nil
	}
	if need := withMargin(WorkPeak); workFree < need {
		return fmt.Errorf("not enough free disk space for the work directory %s: %s needed, %s free",
			workRoot, formatGiB(need), formatGiB(workFree))
	}
	if need := withMargin(OutputSize); gameFree < need {
		return fmt.Errorf("not enough free disk space for the game folder in %s: %s needed, %s free",
			gameDir, formatGiB(need), formatGiB(gameFree))
	}
	return nil
}

// existingAncestor returns path, or its nearest parent that exists, because
// the volume of a directory that is not created yet is the volume of its
// parent.
func existingAncestor(path string) string {
	for {
		if _, err := os.Stat(path); err == nil {
			return path
		}
		parent := filepath.Dir(path)
		if parent == path {
			return path
		}
		path = parent
	}
}

func formatGiB(n uint64) string {
	return fmt.Sprintf("%.1f GiB", float64(n)/(1<<30))
}

// copyBufferSize is the read size while copying, which is also how often
// progress is reported.
const copyBufferSize = 1 << 20

// CopyInputs copies EBOOT.BIN and the PUP into <work>/inputs, checking size
// and SHA-256 against t while copying. They are copied, not linked: deleting a
// link to a read-only file can clear the attribute on the player's original,
// which this code never changes. A source that does not match the pin gives an
// error and no file is left in inputs for it. eboot opens EBOOT.BIN and gives
// its size, because it can come from a disc folder or from inside a disc image.
func (d Dir) CopyInputs(eboot func() (io.ReadCloser, int64, error), pup string, t pins.Target, p ui.Progress) error {
	if err := os.MkdirAll(d.Inputs(), 0o777); err != nil {
		return fmt.Errorf("create inputs directory: %w", err)
	}
	if err := copyVerified(eboot, d.inputPath("EBOOT.BIN"), "EBOOT.BIN", t.EbootBin, p); err != nil {
		return err
	}
	return copyVerified(OpenFile(pup), d.inputPath("PS3UPDAT.PUP"), "PS3UPDAT.PUP", t.Pup, p)
}

// OpenFile is the opener of CopyInputs for a file on disk.
func OpenFile(path string) func() (io.ReadCloser, int64, error) {
	return func() (io.ReadCloser, int64, error) {
		f, err := os.Open(path)
		if err != nil {
			return nil, 0, err
		}
		info, err := f.Stat()
		if err != nil {
			f.Close()
			return nil, 0, err
		}
		return f, info.Size(), nil
	}
}

func copyVerified(open func() (io.ReadCloser, int64, error), dest, name string, pin pins.FilePin,
	p ui.Progress,
) (err error) {
	in, size, err := open()
	if err != nil {
		return fmt.Errorf("copy %s: %w", name, err)
	}
	defer in.Close()
	if size != pin.Size {
		// An earlier copy must not stay behind to be used by mistake.
		os.Remove(dest)
		return fmt.Errorf("%s changed after it was checked: its size is %d bytes, expected %d",
			name, size, pin.Size)
	}

	part := dest + ".part"
	out, err := os.OpenFile(part, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o666)
	if err != nil {
		return fmt.Errorf("copy %s: %w", name, err)
	}
	defer func() {
		if err != nil {
			out.Close()
			os.Remove(part)
			os.Remove(dest)
		}
	}()

	p.Step("Copying " + name)
	defer p.Done()
	h := sha256.New()
	w := &copyWriter{out: out, h: h, total: pin.Size, p: p}
	// The wrapper hides File.WriteTo, which would ignore the buffer.
	n, err := io.CopyBuffer(w, struct{ io.Reader }{in}, make([]byte, copyBufferSize))
	if err != nil {
		return fmt.Errorf("copy %s: %w", name, err)
	}
	if err := out.Close(); err != nil {
		return fmt.Errorf("copy %s: %w", name, err)
	}
	if n != pin.Size || hex.EncodeToString(h.Sum(nil)) != pin.SHA256 {
		return fmt.Errorf("%s changed after it was checked: its SHA-256 differs from the expected value", name)
	}
	if err := os.Rename(part, dest); err != nil {
		return fmt.Errorf("copy %s: %w", name, err)
	}
	return nil
}

// copyWriter writes to the copy, hashes the data and reports the byte count.
type copyWriter struct {
	out   io.Writer
	h     io.Writer
	done  int64
	total int64
	p     ui.Progress
}

func (w *copyWriter) Write(b []byte) (int, error) {
	n, err := w.out.Write(b)
	w.h.Write(b[:n])
	w.done += int64(n)
	w.p.Bytes(w.done, w.total)
	return n, err
}
