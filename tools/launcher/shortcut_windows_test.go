package main

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"
	"unicode/utf16"
)

// A player's game folder can have a name in any language; the shortcut must keep it.
func TestWriteShortcutKeepsJapanesePaths(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "ゲーム")
	if err := os.MkdirAll(dir, 0o777); err != nil {
		t.Fatal(err)
	}
	exe := filepath.Join(dir, "tox2_game.exe")
	if err := os.WriteFile(exe, []byte("MZ"), 0o666); err != nil {
		t.Fatal(err)
	}
	lnk := filepath.Join(dir, "テスト.lnk")
	if err := writeShortcut(lnk, exe); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(lnk)
	if err != nil {
		t.Fatal(err)
	}
	var want bytes.Buffer
	for _, u := range utf16.Encode([]rune("ゲーム")) {
		want.WriteByte(byte(u))
		want.WriteByte(byte(u >> 8))
	}
	if !bytes.Contains(data, want.Bytes()) {
		t.Error("the shortcut does not hold the folder name as UTF-16")
	}
	// A second write replaces the first.
	if err := writeShortcut(lnk, exe); err != nil {
		t.Fatalf("second write: %v", err)
	}
}
