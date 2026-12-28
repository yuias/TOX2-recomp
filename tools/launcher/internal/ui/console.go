// Package ui holds everything the launcher shows to or asks of the player:
// file and folder dialogs, the yes/no prompt, the progress line and the
// console setup.
package ui

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

var (
	// ErrCancelled is returned when the player closes a dialog without choosing.
	ErrCancelled = errors.New("cancelled")
	// ErrNoDialog is returned on systems that have no dialog implementation.
	ErrNoDialog = errors.New("no file dialog is available on this system")
)

// UsageError reports a missing or unusable command-line input. The caller
// exits with the usage exit code for it.
type UsageError struct{ Msg string }

func (e *UsageError) Error() string { return e.Msg }

// stdin is shared by Confirm and PressEnterToClose. One buffered reader keeps
// answers that arrive together on a pipe from being dropped between calls.
// stdout is a variable so tests can capture the prompts.
var (
	stdin  = bufio.NewReader(os.Stdin)
	stdout = io.Writer(os.Stdout)
)

// pickFolder and pickFile are variables so tests can replace the dialogs.
var (
	pickFolder = platformPickFolder
	pickFile   = platformPickFile
)

// PickFolder opens the system folder dialog. It returns ErrCancelled when the
// player cancels and ErrNoDialog where no dialog exists.
func PickFolder(title string) (string, error) { return pickFolder(title) }

// PickFile opens the system file dialog. filter holds (display name, pattern)
// pairs such as {"PS3UPDAT.PUP", "PS3UPDAT.PUP"}; an empty filter shows all
// files.
func PickFile(title string, filter [][2]string) (string, error) { return pickFile(title, filter) }

// Confirm asks a yes/no question on the console and reads the answer from
// stdin. Only "y" and "yes" (any case) count as yes. It returns an error when
// stdin ends before an answer arrives.
func Confirm(question string) (bool, error) {
	fmt.Fprintf(stdout, "%s [y/N] ", question)
	line, err := stdin.ReadString('\n')
	if err != nil && line == "" {
		return false, fmt.Errorf("read answer: %w", err)
	}
	switch strings.ToLower(strings.TrimSpace(line)) {
	case "y", "yes":
		return true, nil
	}
	return false, nil
}

// PressEnterToClose keeps a console that exists only for this process open
// after the run, so the player can read the last lines.
func PressEnterToClose() {
	fmt.Fprint(stdout, "\nPress Enter to close.")
	_, _ = stdin.ReadString('\n')
}

// IsInteractive reports whether both stdin and stdout are consoles, which is
// the condition for asking the player anything.
func IsInteractive() bool { return isTerminal(os.Stdin) && isTerminal(os.Stdout) }

// ResolvePaths returns the absolute game directory and PUP path. A value given
// as an argument wins over a dialog. A missing value opens a dialog unless
// noDialogs is set or the console is not interactive, which is a usage error.
// Before the game dialog the player says whether the game is a disc folder or
// an .iso file. Choosing PS3_GAME itself is accepted and replaced by its parent.
func ResolvePaths(gameDir, pup string, interactive, noDialogs bool) (string, string, error) {
	canDialog := interactive && !noDialogs
	if gameDir == "" {
		if !canDialog {
			return "", "", &UsageError{"--game-dir is required when dialogs are not available"}
		}
		image, err := askDiscImage()
		if err != nil {
			return "", "", err
		}
		var picked string
		if image {
			picked, err = PickFile("Select the decrypted disc image (.iso)",
				[][2]string{{"Disc image (*.iso)", "*.iso"}, {"All files", "*.*"}})
		} else {
			picked, err = PickFolder("Select the decrypted disc folder (the one that contains PS3_GAME)")
		}
		if err != nil {
			return "", "", dialogError("--game-dir", err)
		}
		gameDir = picked
	}
	if pup == "" {
		if !canDialog {
			return "", "", &UsageError{"--pup is required when dialogs are not available"}
		}
		picked, err := PickFile("Select PS3UPDAT.PUP (firmware 4.93)",
			[][2]string{{"PS3UPDAT.PUP", "PS3UPDAT.PUP"}, {"All files", "*.*"}})
		if err != nil {
			return "", "", dialogError("--pup", err)
		}
		pup = picked
	}

	gameDir, err := filepath.Abs(gameDir)
	if err != nil {
		return "", "", fmt.Errorf("resolve game directory: %w", err)
	}
	if strings.EqualFold(filepath.Base(gameDir), "PS3_GAME") {
		gameDir = filepath.Dir(gameDir)
	}
	pup, err = filepath.Abs(pup)
	if err != nil {
		return "", "", fmt.Errorf("resolve PUP path: %w", err)
	}
	return gameDir, pup, nil
}

// askDiscImage asks whether the game is a disc folder or an .iso file. An
// empty answer means a folder, the launcher's original input.
func askDiscImage() (bool, error) {
	fmt.Fprint(stdout, "Is your game a disc folder or an .iso file? Type f for folder or i for iso [f] ")
	line, err := stdin.ReadString('\n')
	if err != nil && line == "" {
		return false, fmt.Errorf("read answer: %w", err)
	}
	switch strings.ToLower(strings.TrimSpace(line)) {
	case "i", "iso":
		return true, nil
	}
	return false, nil
}

// PickUSACopy asks for the North American copy (BLUS31397) the English text is
// taken from, as a folder or an .iso, and returns its path; an empty path means
// the player keeps the Japanese text.
func PickUSACopy() (string, error) {
	fmt.Fprintln(stdout, "English text: the launcher takes it from your North American copy (BLUS31397).")
	fmt.Fprint(stdout, "Is it a disc folder or an .iso file? Type f for folder, i for iso, or s to skip and keep the Japanese text [f] ")
	line, err := stdin.ReadString('\n')
	if err != nil && line == "" {
		return "", fmt.Errorf("read answer: %w", err)
	}
	var picked string
	switch strings.ToLower(strings.TrimSpace(line)) {
	case "s", "skip":
		return "", nil
	case "i", "iso":
		picked, err = PickFile("Select the decrypted North American disc image (.iso)",
			[][2]string{{"Disc image (*.iso)", "*.iso"}, {"All files", "*.*"}})
	default:
		picked, err = PickFolder("Select the decrypted North American disc folder (the one that contains PS3_GAME)")
	}
	if err != nil {
		return "", dialogError("--usa-dir", err)
	}
	return filepath.Abs(picked)
}

// PickDLC asks for the player's decrypted DLC, as the BLJS10188 folder or the
// DLC English patch's zip, and returns its path; an empty path installs no DLC.
func PickDLC() (string, error) {
	fmt.Fprintln(stdout, "English DLC: the launcher translates your own DLC, already decrypted (the BLJS10188 folder).")
	fmt.Fprint(stdout, "Is it a folder or a zip? Type f for folder, z for zip, or s to skip [s] ")
	line, err := stdin.ReadString('\n')
	if err != nil && line == "" {
		return "", fmt.Errorf("read answer: %w", err)
	}
	var picked string
	switch strings.ToLower(strings.TrimSpace(line)) {
	case "f", "folder":
		picked, err = PickFolder("Select the decrypted DLC folder (BLJS10188, the one that contains USRDIR)")
	case "z", "zip":
		picked, err = PickFile("Select the DLC zip", [][2]string{{"Zip archive (*.zip)", "*.zip"}, {"All files", "*.*"}})
	default:
		return "", nil
	}
	if err != nil {
		return "", dialogError("--dlc-dir", err)
	}
	return filepath.Abs(picked)
}

// dialogError keeps a cancel as ErrCancelled and turns a missing dialog into a
// usage error that names the flag to use instead.
func dialogError(flagName string, err error) error {
	if errors.Is(err, ErrNoDialog) {
		return &UsageError{fmt.Sprintf("%s is required: %v", flagName, err)}
	}
	return err
}

// Progress reports the stages of a run to the player. Implementations are safe
// for concurrent use.
type Progress interface {
	// Step starts a named stage and prints its heading.
	Step(name string)
	// Bytes reports a transfer; total <= 0 means the size is unknown.
	Bytes(done, total int64)
	// Count reports finished units out of total (for example build targets).
	Count(done, total int)
	// Warn prints a warning line.
	Warn(msg string)
	// Done ends the current stage and prints its elapsed time.
	Done()
}

// plainStep is the number of percent points between lines when the output is
// not a console and an updating line is not possible.
const plainStep = 10

// plainUnknownStep is the plain-mode line interval for byte progress without a
// known total (pins that carry only a hash).
const plainUnknownStep = 100 << 20

// redrawInterval limits how often an updating console line is rewritten.
const redrawInterval = 100 * time.Millisecond

type consoleProgress struct {
	mu  sync.Mutex
	w   io.Writer
	tty bool
	now func() time.Time

	step          string
	started       time.Time
	transferStart time.Time // start of the current transfer, for its rate
	lastDraw      time.Time
	lineLen       int   // length of the updating line currently on screen (tty only)
	lastBand      int   // last band printed (plain only)
	lastDone      int64 // last progress value reported
}

// NewConsoleProgress prints to w. When w is a console, byte and count progress
// share one updating line; otherwise it prints plain lines at coarse steps.
func NewConsoleProgress(w io.Writer) Progress {
	tty := false
	if f, ok := w.(*os.File); ok {
		tty = isTerminal(f)
	}
	return newConsoleProgress(w, tty, time.Now)
}

func newConsoleProgress(w io.Writer, tty bool, now func() time.Time) *consoleProgress {
	return &consoleProgress{w: w, tty: tty, now: now, lastBand: -1}
}

// endLine finishes the updating line so the next output starts on a new one.
func (c *consoleProgress) endLine() {
	if c.lineLen > 0 {
		fmt.Fprintln(c.w)
		c.lineLen = 0
	}
}

func (c *consoleProgress) Step(name string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.endLine()
	c.step = name
	c.started = c.now()
	c.transferStart = c.started
	c.lastDraw = time.Time{}
	c.lastBand = -1
	c.lastDone = 0
	fmt.Fprintln(c.w, name)
}

func (c *consoleProgress) Warn(msg string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.endLine()
	fmt.Fprintf(c.w, "warning: %s\n", msg)
}

func (c *consoleProgress) Done() {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.endLine()
	if c.step == "" {
		return
	}
	fmt.Fprintf(c.w, "  done in %s\n", formatElapsed(c.now().Sub(c.started)))
	c.step = ""
}

func (c *consoleProgress) Bytes(done, total int64) {
	c.mu.Lock()
	defer c.mu.Unlock()
	restart := c.restart(done)
	if restart {
		c.transferStart = c.now()
	}
	text := formatSize(done)
	band := -1
	if total > 0 {
		percent := int(min(done*100/total, 100))
		text += " / " + formatSize(total) + fmt.Sprintf(" (%d %%)", percent)
		band = percent / plainStep
	} else {
		// Without a total, a redirected log still gets a line per plainUnknownStep bytes.
		band = int(done / plainUnknownStep)
	}
	if !c.transferStart.IsZero() {
		// The rate is the average since the transfer began; it is not shown in
		// the first second, where it would swing widely.
		if elapsed := c.now().Sub(c.transferStart).Seconds(); elapsed >= 1 && done > 0 {
			text += ", " + formatSize(int64(float64(done)/elapsed)) + "/s"
		}
	}
	c.update(text, band, restart, done >= total && total > 0)
}

// restart reports whether done starts a new transfer within the step: a value
// lower than the previous one cannot belong to the same transfer.
func (c *consoleProgress) restart(done int64) bool {
	r := done < c.lastDone
	c.lastDone = done
	return r
}

func (c *consoleProgress) Count(done, total int) {
	c.mu.Lock()
	defer c.mu.Unlock()
	restart := c.restart(int64(done))
	text := fmt.Sprintf("%d", done)
	band := -1
	if total > 0 {
		percent := min(done*100/total, 100)
		text = fmt.Sprintf("%d/%d (%d %%)", done, total, percent)
		band = percent / plainStep
	}
	c.update(text, band, restart, total > 0 && done >= total)
}

// update shows text as the step's progress line. band is the plain-mode band
// of the value (-1: none), restart marks a new transfer within the step, and
// final forces a draw so the last value is never skipped by the redraw limit.
func (c *consoleProgress) update(text string, band int, restart, final bool) {
	if !c.tty {
		// A line per band keeps a redirected log short.
		if restart {
			c.lastBand = -1
		}
		if band >= 0 && band > c.lastBand {
			c.lastBand = band
			fmt.Fprintf(c.w, "  %s\n", text)
		}
		return
	}
	now := c.now()
	if !final && now.Sub(c.lastDraw) < redrawInterval {
		return
	}
	c.lastDraw = now
	line := "  " + text
	pad := ""
	if n := c.lineLen - len(line); n > 0 {
		pad = strings.Repeat(" ", n)
	}
	fmt.Fprintf(c.w, "\r%s%s", line, pad)
	c.lineLen = len(line)
}

// formatSize prints a byte count with binary units.
func formatSize(n int64) string {
	const unit = 1024
	if n < unit {
		return fmt.Sprintf("%d B", n)
	}
	value, suffix := float64(n), ""
	for _, s := range []string{"KiB", "MiB", "GiB", "TiB"} {
		value /= unit
		suffix = s
		if value < unit {
			break
		}
	}
	return fmt.Sprintf("%.1f %s", value, suffix)
}

func formatElapsed(d time.Duration) string {
	d = d.Round(time.Second)
	if d < time.Minute {
		return d.String()
	}
	return fmt.Sprintf("%dm%02ds", int(d.Minutes()), int(d.Seconds())%60)
}
