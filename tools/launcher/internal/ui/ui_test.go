package ui

import (
	"bufio"
	"bytes"
	"errors"
	"io"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// fakePickers replaces the dialogs for one test and records the calls.
type fakePickers struct {
	folder, file           string
	folderErr, fileErr     error
	folderCalls, fileCalls int
	fileFilter             [][2]string
	// answers is typed at the folder-or-iso question; empty picks the folder.
	answers string
}

func (f *fakePickers) install(t *testing.T) {
	t.Helper()
	oldFolder, oldFile, oldIn, oldOut := pickFolder, pickFile, stdin, stdout
	t.Cleanup(func() { pickFolder, pickFile, stdin, stdout = oldFolder, oldFile, oldIn, oldOut })
	stdin = bufio.NewReader(strings.NewReader(f.answers + "\n"))
	stdout = io.Discard
	pickFolder = func(string) (string, error) {
		f.folderCalls++
		return f.folder, f.folderErr
	}
	pickFile = func(_ string, filter [][2]string) (string, error) {
		f.fileCalls++
		f.fileFilter = filter
		return f.file, f.fileErr
	}
}

func TestResolvePathsPrecedence(t *testing.T) {
	dir := t.TempDir()
	argGame := filepath.Join(dir, "arg-game")
	argPup := filepath.Join(dir, "arg-pup", "PS3UPDAT.PUP")
	pickedGame := filepath.Join(dir, "picked-game")
	pickedPup := filepath.Join(dir, "picked-pup", "PS3UPDAT.PUP")

	tests := []struct {
		name                  string
		gameArg, pupArg       string
		wantGame, wantPup     string
		wantFolder, wantFiles int
	}{
		{"both arguments", argGame, argPup, argGame, argPup, 0, 0},
		{"game dir argument only", argGame, "", argGame, pickedPup, 0, 1},
		{"pup argument only", "", argPup, pickedGame, argPup, 1, 0},
		{"no arguments", "", "", pickedGame, pickedPup, 1, 1},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			f := &fakePickers{folder: pickedGame, file: pickedPup}
			f.install(t)
			game, pup, err := ResolvePaths(tc.gameArg, tc.pupArg, true, false)
			if err != nil {
				t.Fatal(err)
			}
			if game != tc.wantGame || pup != tc.wantPup {
				t.Errorf("got (%q, %q), want (%q, %q)", game, pup, tc.wantGame, tc.wantPup)
			}
			if f.folderCalls != tc.wantFolder || f.fileCalls != tc.wantFiles {
				t.Errorf("dialog calls: folder %d file %d, want %d and %d",
					f.folderCalls, f.fileCalls, tc.wantFolder, tc.wantFiles)
			}
		})
	}

	t.Run("the PUP dialog filters on PS3UPDAT.PUP first", func(t *testing.T) {
		f := &fakePickers{folder: pickedGame, file: pickedPup}
		f.install(t)
		if _, _, err := ResolvePaths("", "", true, false); err != nil {
			t.Fatal(err)
		}
		if len(f.fileFilter) == 0 || f.fileFilter[0][1] != "PS3UPDAT.PUP" {
			t.Errorf("filter = %v", f.fileFilter)
		}
	})

	t.Run("answering i opens the file dialog for an .iso", func(t *testing.T) {
		image := filepath.Join(dir, "game.iso")
		f := &fakePickers{file: image, answers: "i"}
		f.install(t)
		game, _, err := ResolvePaths("", argPup, true, false)
		if err != nil {
			t.Fatal(err)
		}
		if game != image || f.folderCalls != 0 || f.fileCalls != 1 {
			t.Errorf("game %q, folder calls %d, file calls %d", game, f.folderCalls, f.fileCalls)
		}
		if len(f.fileFilter) == 0 || f.fileFilter[0][1] != "*.iso" {
			t.Errorf("filter = %v", f.fileFilter)
		}
	})

	t.Run("cancel is reported as ErrCancelled", func(t *testing.T) {
		f := &fakePickers{folderErr: ErrCancelled}
		f.install(t)
		_, _, err := ResolvePaths("", argPup, true, false)
		if !errors.Is(err, ErrCancelled) {
			t.Errorf("err = %v, want ErrCancelled", err)
		}
		var usage *UsageError
		if errors.As(err, &usage) {
			t.Error("a cancel must not be a usage error")
		}
	})

	t.Run("a missing dialog is a usage error", func(t *testing.T) {
		f := &fakePickers{folderErr: ErrNoDialog}
		f.install(t)
		_, _, err := ResolvePaths("", argPup, true, false)
		var usage *UsageError
		if !errors.As(err, &usage) {
			t.Errorf("err = %v, want a usage error", err)
		}
	})
}

func TestResolvePathsNormalisesPS3GAME(t *testing.T) {
	disc := filepath.Join(t.TempDir(), "disc")
	pup := filepath.Join(t.TempDir(), "PS3UPDAT.PUP")

	for _, tc := range []struct{ name, arg string }{
		{"upper case", filepath.Join(disc, "PS3_GAME")},
		{"mixed case", filepath.Join(disc, "ps3_game")},
		{"trailing separator", filepath.Join(disc, "PS3_GAME") + string(filepath.Separator)},
		{"already the parent", disc},
	} {
		t.Run("argument, "+tc.name, func(t *testing.T) {
			f := &fakePickers{}
			f.install(t)
			game, _, err := ResolvePaths(tc.arg, pup, true, false)
			if err != nil {
				t.Fatal(err)
			}
			if game != disc {
				t.Errorf("game dir = %q, want %q", game, disc)
			}
		})
	}

	t.Run("dialog", func(t *testing.T) {
		f := &fakePickers{folder: filepath.Join(disc, "PS3_GAME")}
		f.install(t)
		game, _, err := ResolvePaths("", pup, true, false)
		if err != nil {
			t.Fatal(err)
		}
		if game != disc {
			t.Errorf("game dir = %q, want %q", game, disc)
		}
	})

	t.Run("a folder that only contains the name is kept", func(t *testing.T) {
		f := &fakePickers{}
		f.install(t)
		arg := filepath.Join(disc, "PS3_GAME_backup")
		game, _, err := ResolvePaths(arg, pup, true, false)
		if err != nil {
			t.Fatal(err)
		}
		if game != arg {
			t.Errorf("game dir = %q, want %q", game, arg)
		}
	})
}

func TestNoDialogsIsUsageError(t *testing.T) {
	dir := t.TempDir()
	game := filepath.Join(dir, "disc")
	pup := filepath.Join(dir, "PS3UPDAT.PUP")

	tests := []struct {
		name                  string
		game, pup             string
		interactive, noDialog bool
	}{
		{"--no-dialogs, no game dir", "", pup, true, true},
		{"--no-dialogs, no PUP", game, "", true, true},
		{"--no-dialogs, nothing given", "", "", true, true},
		{"not interactive, no game dir", "", pup, false, false},
		{"not interactive, no PUP", game, "", false, false},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			f := &fakePickers{folder: game, file: pup}
			f.install(t)
			_, _, err := ResolvePaths(tc.game, tc.pup, tc.interactive, tc.noDialog)
			var usage *UsageError
			if !errors.As(err, &usage) {
				t.Fatalf("err = %v, want a usage error", err)
			}
			if f.folderCalls+f.fileCalls != 0 {
				t.Error("a dialog was opened")
			}
		})
	}

	t.Run("both arguments need no dialog", func(t *testing.T) {
		f := &fakePickers{}
		f.install(t)
		if _, _, err := ResolvePaths(game, pup, false, true); err != nil {
			t.Fatal(err)
		}
	})
}

func TestConfirm(t *testing.T) {
	for _, tc := range []struct {
		input string
		want  bool
	}{
		{"y\n", true},
		{"Y\n", true},
		{"yes\r\n", true},
		{" YES \n", true},
		{"n\n", false},
		{"\n", false},
		{"maybe\n", false},
		{"y", true}, // the last line may lack a newline
	} {
		oldIn, oldOut := stdin, stdout
		var out bytes.Buffer
		stdin, stdout = bufio.NewReader(strings.NewReader(tc.input)), &out
		got, err := Confirm("Continue?")
		stdin, stdout = oldIn, oldOut
		if err != nil || got != tc.want {
			t.Errorf("input %q: got (%v, %v), want %v", tc.input, got, err, tc.want)
		}
		if !strings.Contains(out.String(), "Continue?") {
			t.Errorf("input %q: question not printed: %q", tc.input, out.String())
		}
	}

	t.Run("end of input is an error", func(t *testing.T) {
		oldIn, oldOut := stdin, stdout
		defer func() { stdin, stdout = oldIn, oldOut }()
		stdin, stdout = bufio.NewReader(strings.NewReader("")), &bytes.Buffer{}
		if got, err := Confirm("Continue?"); got || err == nil {
			t.Errorf("got (%v, %v), want (false, error)", got, err)
		}
	})
}

func TestProgressPlain(t *testing.T) {
	var out bytes.Buffer
	p := newConsoleProgress(&out, false, time.Now)
	p.Step("Download")
	for done := int64(0); done <= 100; done++ {
		p.Bytes(done, 100)
	}
	p.Warn("slow")
	p.Done()

	text := out.String()
	if strings.Contains(text, "\r") {
		t.Errorf("plain output has carriage returns: %q", text)
	}
	lines := strings.Split(strings.TrimRight(text, "\n"), "\n")
	// heading, bands 0..10 (11 lines), warning, done
	if len(lines) != 14 {
		t.Fatalf("got %d lines, want 14:\n%s", len(lines), text)
	}
	if lines[0] != "Download" || !strings.HasSuffix(lines[11], "(100 %)") ||
		lines[12] != "warning: slow" || !strings.HasPrefix(lines[13], "  done in ") {
		t.Errorf("unexpected output:\n%s", text)
	}
}

func TestProgressPlainSecondTransferInSameStep(t *testing.T) {
	var out bytes.Buffer
	p := newConsoleProgress(&out, false, time.Now)
	p.Step("Hash")
	p.Bytes(0, 100)
	p.Bytes(100, 100)
	p.Bytes(0, 50)
	p.Bytes(50, 50)
	if got := strings.Count(out.String(), "(100 %)"); got != 2 {
		t.Errorf("got %d completed transfers, want 2:\n%s", got, out.String())
	}
}

func TestProgressRateIsPerTransfer(t *testing.T) {
	var out bytes.Buffer
	now := time.Unix(1000, 0)
	p := newConsoleProgress(&out, false, func() time.Time { return now })
	p.Step("Download")
	now = now.Add(10 * time.Second)
	p.Bytes(100<<20, 100<<20)
	now = now.Add(time.Second)
	p.Bytes(0, 50<<20) // a second transfer starts here
	now = now.Add(time.Second)
	p.Bytes(10<<20, 50<<20)
	if !strings.Contains(out.String(), "10.0 MiB/s") {
		t.Errorf("rate of the second transfer is not measured from its own start:\n%s", out.String())
	}
}

func TestProgressPlainUnknownTotal(t *testing.T) {
	var out bytes.Buffer
	p := newConsoleProgress(&out, false, time.Now)
	p.Step("Download")
	for done := int64(0); done <= 350<<20; done += 10 << 20 {
		p.Bytes(done, 0)
	}
	// The step name, then lines at 0, 100, 200 and 300 MiB.
	if got := strings.Count(out.String(), "\n"); got != 5 {
		t.Errorf("got %d lines, want 5:\n%s", got, out.String())
	}
}

func TestProgressConsoleUpdatesOneLine(t *testing.T) {
	var out bytes.Buffer
	now := time.Unix(1000, 0)
	p := newConsoleProgress(&out, true, func() time.Time { return now })
	p.Step("Build")
	p.Count(1, 10)
	now = now.Add(10 * time.Millisecond)
	p.Count(2, 10) // inside the redraw interval: skipped
	now = now.Add(time.Second)
	p.Count(5, 10)
	p.Count(10, 10) // the final value is always drawn
	p.Warn("careful")
	p.Done()

	text := out.String()
	if strings.Contains(text, "2/10") {
		t.Errorf("a redraw inside the interval was not skipped: %q", text)
	}
	for _, want := range []string{"\r  1/10 (10 %)", "\r  5/10 (50 %)", "\r  10/10 (100 %)\nwarning: careful\n"} {
		if !strings.Contains(text, want) {
			t.Errorf("output lacks %q: %q", want, text)
		}
	}
}

func TestProgressConsoleErasesLongerLine(t *testing.T) {
	var out bytes.Buffer
	now := time.Unix(1000, 0)
	p := newConsoleProgress(&out, true, func() time.Time { return now })
	p.Step("Download")
	p.Bytes(1024*1024, 0) // unknown total; the next line is shorter
	now = now.Add(time.Second)
	p.Bytes(0, 0)
	segments := strings.Split(out.String(), "\r")
	first, second := segments[1], segments[2]
	if len(second) < len(first) {
		t.Errorf("second line %q does not cover the first %q", second, first)
	}
}

func TestFormatSize(t *testing.T) {
	for _, tc := range []struct {
		n    int64
		want string
	}{
		{0, "0 B"},
		{1023, "1023 B"},
		{1024, "1.0 KiB"},
		{301 * 1024 * 1024, "301.0 MiB"},
		{1536 * 1024 * 1024, "1.5 GiB"},
	} {
		if got := formatSize(tc.n); got != tc.want {
			t.Errorf("formatSize(%d) = %q, want %q", tc.n, got, tc.want)
		}
	}
}
