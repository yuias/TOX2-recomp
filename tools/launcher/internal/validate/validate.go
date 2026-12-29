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
	"slices"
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

// maxSFOSize bounds the PARAM.SFO read; real files are about a kilobyte.
const maxSFOSize = 1 << 20

// copyBufferSize is the read size while hashing, which is also how often
// progress is reported.
const copyBufferSize = 1 << 20

// Check validates the disc folder, the PUP and the output locations. It does
// not stop at the first problem, so the player sees everything to fix at once.
// hddDir is the save data directory the placed game will use; the game
// directory must not contain it. Hashing the 200 MB PUP reports through p.
//
// The release is the one of targets whose pinned hash EBOOT.BIN has: the hash
// decides which code is built, so the player is not asked. It is returned, and
// is valid only when there are no problems.
func Check(gameDir, pup, hddDir string, targets []pins.Target, p ui.Progress) (pins.Target, []Problem) {
	var release pins.Target
	var problems []Problem
	add := func(path, format string, args ...any) {
		problems = append(problems, Problem{Path: path, Message: fmt.Sprintf(format, args...)})
	}

	if info, err := os.Stat(gameDir); err != nil || !info.IsDir() {
		add(gameDir, "The disc folder does not exist or is not a folder.")
	} else {
		sfoPath := filepath.Join(gameDir, "PS3_GAME", "PARAM.SFO")
		titleID, msg := readTitleID(sfoPath, targets)
		if msg != "" {
			add(sfoPath, "%s", msg)
		}

		ebootPath := filepath.Join(gameDir, "PS3_GAME", "USRDIR", "EBOOT.BIN")
		expected := "the " + titleID
		if titleID == "" {
			expected = "a supported"
		}
		ebootPins := make([]pins.FilePin, len(targets))
		for i, t := range targets {
			ebootPins[i] = t.EbootBin
		}
		notDisc := fmt.Sprintf("EBOOT.BIN is not %s disc executable (it may be a game update)", expected)
		if i, msg := checkFile(ebootPath, "EBOOT.BIN", notDisc, ebootPins, p); msg != "" {
			add(ebootPath, "%s", msg)
		} else if release = targets[i]; titleID != "" && titleID != release.TitleID {
			add(ebootPath, "EBOOT.BIN belongs to %s, but the disc is %s.", release.TitleID, titleID)
		}

		if msg := checkWritable(gameDir); msg != "" {
			add(gameDir, "%s", msg)
		}
		exePath := filepath.Join(gameDir, "tox2", "bin", "tox2_game.exe")
		if msg := checkNotRunning(exePath); msg != "" {
			add(exePath, "%s", msg)
		}
	}

	notPup := "PS3UPDAT.PUP is not the firmware 4.93 update file"
	if _, msg := checkFile(pup, "PS3UPDAT.PUP", notPup, []pins.FilePin{targets[0].Pup}, p); msg != "" {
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
	return release, problems
}

// readTitleID returns the title ID of the PARAM.SFO at path when it is one of
// the targets, and otherwise an empty ID and the reason.
func readTitleID(path string, targets []pins.Target) (titleID, problem string) {
	f, err := os.Open(path)
	if errors.Is(err, fs.ErrNotExist) {
		return "", "PARAM.SFO was not found in PS3_GAME. Select the decrypted disc folder, the one that contains PS3_GAME."
	}
	if err != nil {
		return "", fmt.Sprintf("PARAM.SFO cannot be opened: %v", err)
	}
	defer f.Close()
	data, err := io.ReadAll(io.LimitReader(f, maxSFOSize+1))
	if err != nil {
		return "", fmt.Sprintf("PARAM.SFO cannot be read: %v", err)
	}
	if len(data) > maxSFOSize {
		return "", "PARAM.SFO is not a valid PARAM.SFO (it is too large)."
	}
	strs, err := parseSFOStrings(data)
	if err != nil {
		return "", fmt.Sprintf("PARAM.SFO is not valid (%v).", err)
	}
	got := strs["TITLE_ID"]
	for _, t := range targets {
		if got == t.TitleID {
			return got, ""
		}
	}
	if got == "" {
		return "", fmt.Sprintf("PARAM.SFO has no title ID. This launcher builds %s only.", pins.TitleIDs(targets))
	}
	return "", fmt.Sprintf("The disc is %s. This launcher builds %s only.", got, pins.TitleIDs(targets))
}

// checkFile compares the size and then the SHA-256 of path with the pins. A file
// that has the size of none is reported without reading it. It returns the index
// of the matching pin and an empty string, or mismatch when there is none.
func checkFile(path, name, mismatch string, want []pins.FilePin, p ui.Progress) (int, string) {
	f, err := os.Open(path)
	if errors.Is(err, fs.ErrNotExist) {
		return -1, fmt.Sprintf("%s was not found.", name)
	}
	if err != nil {
		return -1, fmt.Sprintf("%s cannot be opened: %v.", name, err)
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return -1, fmt.Sprintf("%s cannot be read: %v.", name, err)
	}
	if info.IsDir() {
		return -1, fmt.Sprintf("%s is a folder, not a file.", name)
	}
	if !slices.ContainsFunc(want, func(pin pins.FilePin) bool { return pin.Size == info.Size() }) {
		return -1, mismatch
	}

	p.Step("Checking " + name)
	defer p.Done()
	h := sha256.New()
	// The wrapper hides File.WriteTo, which would ignore the buffer and report
	// progress in smaller steps.
	_, err = io.CopyBuffer(&hashProgress{h: h, total: info.Size(), p: p}, struct{ io.Reader }{f},
		make([]byte, copyBufferSize))
	if err != nil {
		return -1, fmt.Sprintf("%s cannot be read: %v.", name, err)
	}
	got := pins.FilePin{Size: info.Size(), SHA256: hex.EncodeToString(h.Sum(nil))}
	if i := slices.Index(want, got); i >= 0 {
		return i, ""
	}
	return -1, mismatch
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
// write: <gameDir>/tox2 when it exists, else gameDir itself. The read-only
// attribute of a directory does not block file creation, so only an actual
// create and delete detects a folder the player cannot write. It returns an
// empty string on success.
func checkWritable(gameDir string) string {
	dir := gameDir
	if info, err := os.Stat(filepath.Join(gameDir, "tox2")); err == nil && info.IsDir() {
		dir = filepath.Join(gameDir, "tox2")
	}
	f, err := os.CreateTemp(dir, ".tox2-write-test-*")
	if err != nil {
		return fmt.Sprintf("The launcher cannot write to %s (%v). The game is placed in a tox2 folder inside the "+
			"disc folder, so that folder must be writable.", dir, err)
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
