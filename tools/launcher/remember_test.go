package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestLastInputsRoundTrip(t *testing.T) {
	tmp := t.TempDir()
	hdd := filepath.Join(tmp, "tox2-pvp", "hdd")
	game := filepath.Join(tmp, "ゲーム")
	pup := filepath.Join(tmp, "PS3UPDAT.PUP")
	if err := os.MkdirAll(game, 0o777); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(pup, []byte("pup"), 0o666); err != nil {
		t.Fatal(err)
	}
	if _, ok := loadLastInputs(hdd); ok {
		t.Fatal("inputs remembered before any were saved")
	}
	if err := saveLastInputs(hdd, lastInputs{GameDir: game, Pup: pup}); err != nil {
		t.Fatal(err)
	}
	got, ok := loadLastInputs(hdd)
	if !ok || got.GameDir != game || got.Pup != pup {
		t.Fatalf("got %+v, %v", got, ok)
	}
	// A path that is gone makes the whole entry count as nothing remembered.
	if err := os.Remove(pup); err != nil {
		t.Fatal(err)
	}
	if _, ok := loadLastInputs(hdd); ok {
		t.Error("inputs offered although the PUP is gone")
	}
}

func TestSecondRunUsesRememberedInputs(t *testing.T) {
	h := newHarness(t)
	if code := h.run(); code != exitOK {
		t.Fatalf("first run: exit %d", code)
	}
	h.again()
	h.f.o.gameDir, h.f.o.pup = "", ""
	if code := h.run(); code != exitOK {
		t.Fatalf("second run without inputs: exit %d", code)
	}
	if !strings.Contains(h.out.String(), "Files from the last run:") {
		t.Errorf("the remembered files were not shown:\n%s", h.out.String())
	}
}

func TestArgumentsWinOverRememberedInputs(t *testing.T) {
	h := newHarness(t)
	if code := h.run(); code != exitOK {
		t.Fatalf("first run: exit %d", code)
	}
	h.again()
	if code := h.run(); code != exitOK {
		t.Fatalf("second run: exit %d", code)
	}
	if strings.Contains(h.out.String(), "Files from the last run:") {
		t.Error("the remembered files were offered although --game-dir and --pup were given")
	}
}
