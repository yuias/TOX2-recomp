// Package validate checks the player's inputs before anything is downloaded:
// the disc folder, the firmware update file and the places the game will be
// written to.
package validate

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
)

// Problem is one reason the inputs were refused. Message is written for the
// player and does not repeat Path, which names the file or folder involved.
type Problem struct {
	Path    string
	Message string
}

// Disc is the game the player selected: the decrypted disc folder or a
// decrypted disc image.
type Disc struct {
	// Path is the folder that contains PS3_GAME, or the .iso file.
	Path string
	// Root is the folder the game is placed in, as <Root>/tox2-pvp: Path for a
	// folder, the folder of the .iso for an image.
	Root string
	// Image is true for a disc image.
	Image bool
	// Open returns a file of the disc by its slash path below the disc root
	// ("PS3_GAME/PARAM.SFO") and its size. A missing file is an error that
	// wraps fs.ErrNotExist.
	Open func(rel string) (io.ReadCloser, int64, error)
	// OpenAt is Open for random access.
	OpenAt func(rel string) (ReadAtCloser, int64, error)
}

// ReadAtCloser is a file of a disc opened for random access.
type ReadAtCloser interface {
	io.ReaderAt
	io.Closer
}

// FolderDisc is the disc folder at path.
func FolderDisc(path string) Disc {
	return Disc{Path: path, Root: path,
		Open: func(rel string) (io.ReadCloser, int64, error) {
			return openFile(filepath.Join(path, filepath.FromSlash(rel)))
		},
		OpenAt: func(rel string) (ReadAtCloser, int64, error) {
			return openFile(filepath.Join(path, filepath.FromSlash(rel)))
		},
	}
}

// errIsFolder is the error openFile returns for a folder.
var errIsFolder = errors.New("it is a folder, not a file")

// openFile opens a regular file and returns its size.
func openFile(path string) (*os.File, int64, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, 0, err
	}
	info, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, 0, err
	}
	if info.IsDir() {
		f.Close()
		return nil, 0, errIsFolder
	}
	return f, info.Size(), nil
}

// FilePath is the path to show the player for a file of the disc.
func (d Disc) FilePath(rel string) string { return filepath.Join(d.Path, filepath.FromSlash(rel)) }

// maxSFOSize bounds the PARAM.SFO read; real files are about a kilobyte.
const maxSFOSize = 1 << 20

// copyBufferSize is the read size while hashing, which is also how often
// progress is reported.
const copyBufferSize = 1 << 20

// Check validates the disc folder, the PUP and the output locations. It does
// not stop at the first problem, so the player sees everything to fix at once.
// hddDir is the save data directory the placed game will use; the game
// directory must not contain it. Hashing the 200 MB PUP reports through p.
func Check(disc Disc, pup, hddDir string, t pins.Target, p ui.Progress) []Problem {
	var problems []Problem
	add := func(path, format string, args ...any) {
		problems = append(problems, Problem{Path: path, Message: fmt.Sprintf(format, args...)})
	}

	gameDir := disc.Root
	if info, err := os.Stat(disc.Path); err != nil || (!disc.Image && !info.IsDir()) {
		add(disc.Path, "The disc folder does not exist or is not a folder.")
	} else {
		const sfoRel = "PS3_GAME/PARAM.SFO"
		if msg := checkTitleID(disc, sfoRel, t.TitleID); msg != "" {
			add(disc.FilePath(sfoRel), "%s", msg)
		}

		const ebootRel = "PS3_GAME/USRDIR/EBOOT.BIN"
		notDisc := fmt.Sprintf("EBOOT.BIN is not the %s disc executable (it may be a game update)", t.TitleID)
		if msg := checkOpened(disc.Open, ebootRel, "EBOOT.BIN", notDisc, t.EbootBin, p); msg != "" {
			add(disc.FilePath(ebootRel), "%s", msg)
		}

		if msg := checkWritable(gameDir); msg != "" {
			add(gameDir, "%s", msg)
		}
		exePath := filepath.Join(gameDir, "tox2-pvp", "bin", "tox2_game.exe")
		if msg := checkNotRunning(exePath); msg != "" {
			add(exePath, "%s", msg)
		}
	}

	notPup := "PS3UPDAT.PUP is not the firmware 4.93 update file"
	if msg := checkFile(pup, "PS3UPDAT.PUP", notPup, t.Pup, p); msg != "" {
		add(pup, "%s", msg)
	}

	if hddDir == "" {
		add("", "The save data location could not be determined.")
	} else if contains, err := dirContains(gameDir, hddDir); err != nil {
		add(gameDir, "Cannot compare the disc folder with the save data location: %v", err)
	} else if contains {
		add(gameDir, "The disc folder contains the save data location %s. "+
			"Choose a disc folder that does not contain it.", hddDir)
	}
	return problems
}

// checkTitleID returns an empty string when the disc's PARAM.SFO is one of the
// target title.
func checkTitleID(disc Disc, rel, want string) string {
	f, _, err := disc.Open(rel)
	if errors.Is(err, fs.ErrNotExist) {
		return "PARAM.SFO was not found in PS3_GAME. Select the decrypted disc folder, the one that contains PS3_GAME."
	}
	if err != nil {
		return fmt.Sprintf("PARAM.SFO cannot be opened: %v", err)
	}
	defer f.Close()
	data, err := io.ReadAll(io.LimitReader(f, maxSFOSize+1))
	if err != nil {
		return fmt.Sprintf("PARAM.SFO cannot be read: %v", err)
	}
	if len(data) > maxSFOSize {
		return "PARAM.SFO is not a valid PARAM.SFO (it is too large)."
	}
	strs, err := parseSFOStrings(data)
	if err != nil {
		return fmt.Sprintf("PARAM.SFO is not valid (%v).", err)
	}
	if got := strs["TITLE_ID"]; got != want {
		if got == "" {
			return fmt.Sprintf("PARAM.SFO has no title ID. This launcher builds %s only.", want)
		}
		return fmt.Sprintf("The disc is %s. This launcher builds %s only.", got, want)
	}
	return ""
}

// checkFile compares the size and then the SHA-256 of path with the pin. A size
// mismatch is reported without reading the file. It returns an empty string on
// a match and mismatch when the file is not the pinned one.
func checkFile(path, name, mismatch string, pin pins.FilePin, p ui.Progress) string {
	open := func(string) (io.ReadCloser, int64, error) { return openFile(path) }
	return checkOpened(open, "", name, mismatch, pin, p)
}

// checkOpened is checkFile for the file open returns for rel.
func checkOpened(open func(rel string) (io.ReadCloser, int64, error), rel, name, mismatch string, pin pins.FilePin,
	p ui.Progress,
) string {
	f, size, err := open(rel)
	if errors.Is(err, fs.ErrNotExist) {
		return fmt.Sprintf("%s was not found.", name)
	}
	if errors.Is(err, errIsFolder) {
		return fmt.Sprintf("%s is a folder, not a file.", name)
	}
	if err != nil {
		return fmt.Sprintf("%s cannot be opened: %v.", name, err)
	}
	defer f.Close()
	if size != pin.Size {
		return mismatch
	}

	p.Step("Checking " + name)
	defer p.Done()
	h := sha256.New()
	// The wrapper hides File.WriteTo, which would ignore the buffer and report
	// progress in smaller steps.
	_, err = io.CopyBuffer(&hashProgress{h: h, total: pin.Size, p: p}, struct{ io.Reader }{f},
		make([]byte, copyBufferSize))
	if err != nil {
		return fmt.Sprintf("%s cannot be read: %v.", name, err)
	}
	if hex.EncodeToString(h.Sum(nil)) != pin.SHA256 {
		return mismatch
	}
	return ""
}

// hashProgress hashes what is written to it and reports the byte count.
type hashProgress struct {
	h     io.Writer
	done  int64
	total int64
	p     ui.Progress
}

func (w *hashProgress) Write(b []byte) (int, error) {
	n, err := w.h.Write(b)
	w.done += int64(n)
	w.p.Bytes(w.done, w.total)
	return n, err
}

// checkWritable creates and removes a temporary file where the launcher will
// write: <gameDir>/tox2-pvp when it exists, else gameDir itself. The read-only
// attribute of a directory does not block file creation, so only an actual
// create and delete detects a folder the player cannot write. It returns an
// empty string on success.
func checkWritable(gameDir string) string {
	dir := gameDir
	if info, err := os.Stat(filepath.Join(gameDir, "tox2-pvp")); err == nil && info.IsDir() {
		dir = filepath.Join(gameDir, "tox2-pvp")
	}
	f, err := os.CreateTemp(dir, ".tox2-write-test-*")
	if err != nil {
		return fmt.Sprintf("The launcher cannot write to %s (%v). The game is placed in a tox2-pvp folder in the "+
			"folder of the disc folder or disc image, so that folder must be writable.", dir, err)
	}
	name := f.Name()
	f.Close()
	if err := os.Remove(name); err != nil {
		return fmt.Sprintf("The launcher cannot delete a test file in %s (%v).", dir, err)
	}
	return ""
}

// checkNotRunning returns a message when the installed exe cannot be opened for
// writing, which on Windows is the case while the game runs. A missing file is
// the normal first-run state.
func checkNotRunning(exePath string) string {
	f, err := os.OpenFile(exePath, os.O_WRONLY, 0)
	if errors.Is(err, fs.ErrNotExist) {
		return ""
	}
	if err != nil {
		return "tox2_game.exe cannot be replaced. If the game is running, close it and run the launcher again."
	}
	f.Close()
	return ""
}

// dirContains reports whether dir is parent or lies inside it. Both are made
// absolute and cleaned, and compared case-insensitively because the volumes
// the game runs on ignore case.
func dirContains(parent, dir string) (bool, error) {
	parent, err := filepath.Abs(parent)
	if err != nil {
		return false, err
	}
	dir, err = filepath.Abs(dir)
	if err != nil {
		return false, err
	}
	parent = strings.ToLower(parent)
	dir = strings.ToLower(dir)
	if dir == parent {
		return true, nil
	}
	return strings.HasPrefix(dir, strings.TrimRight(parent, string(filepath.Separator))+string(filepath.Separator)), nil
}
