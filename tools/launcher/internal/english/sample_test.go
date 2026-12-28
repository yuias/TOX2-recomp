package english

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"
)

// TestRealTLZCSample decodes a TLZC stream and compares it with its plain
// content, both named by TOX2_TLZC_SAMPLES (a folder with test-big.tlzc and
// test-big.SDBJPN). The samples are game data and stay outside the repository.
func TestRealTLZCSample(t *testing.T) {
	dir := os.Getenv("TOX2_TLZC_SAMPLES")
	if dir == "" {
		t.Skip("TOX2_TLZC_SAMPLES is not set")
	}
	packed, err := os.ReadFile(filepath.Join(dir, "test-big.tlzc"))
	if err != nil {
		t.Fatal(err)
	}
	want, err := os.ReadFile(filepath.Join(dir, "test-big.SDBJPN"))
	if err != nil {
		t.Fatal(err)
	}
	got, err := decodeTLZC(packed)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(got, want) {
		t.Fatalf("decoded %d bytes, want %d equal bytes", len(got), len(want))
	}
	if _, err := parseSDB(got); err != nil {
		t.Fatal(err)
	}
}
