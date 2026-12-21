package english

import (
	"bytes"
	"encoding/binary"
	"os"
	"path/filepath"
	"slices"
	"testing"
)

func TestSDBReadsBackWhatItWrites(t *testing.T) {
	in := []pair{{"STR_A", "Hello", true}, {"STR_B", "", false}, {"", "x", true}, {"STR_C", "", true}}
	got, err := parseSDB(buildSDB(in))
	if err != nil {
		t.Fatal(err)
	}
	if !slices.Equal(got, in) {
		t.Fatalf("got %v, want %v", got, in)
	}
}

func TestSDBPointersAreSelfRelative(t *testing.T) {
	data := buildSDB([]pair{{"K", "V", true}})
	be := binary.BigEndian
	// One entry: the table ends at 16, the key starts there and the value after "K\0".
	if kp, vp := be.Uint32(data[8:]), be.Uint32(data[12:]); kp != 16-8 || vp != 18-12 {
		t.Fatalf("pointers %d %d", kp, vp)
	}
}

func TestStoredTLZCBlocksAreCopied(t *testing.T) {
	content := bytes.Repeat([]byte("abc"), 30000) // 90000 bytes: two blocks, both stored
	tlzc := make([]byte, 0x18)
	copy(tlzc, "TLZC")
	tlzc[5] = 4
	binary.LittleEndian.PutUint32(tlzc[0x0C:], uint32(len(content)))
	tlzc = append(tlzc, 0x5d, 0, 0, 1, 0) // properties: lc3 lp0 pb2, 64 KiB
	tlzc = append(tlzc, 0, 0, 0, 0)       // two stored blocks
	tlzc = append(tlzc, content...)
	got, err := decodeTLZC(tlzc)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(got, content) {
		t.Fatal("stored blocks came out different")
	}
}

func TestPairingPicksTheTableWithMostKeysAndTheFirstOnATie(t *testing.T) {
	inv := map[string][]uint32{"a": {1, 2}, "b": {2}, "c": {3}}
	if best, _ := pairTable([]pair{{key: "a"}, {key: "b"}}, inv); best != 2 {
		t.Fatalf("got %d, want 2", best)
	}
	if best, _ := pairTable([]pair{{key: "a"}}, inv); best != 1 {
		t.Fatalf("tie: got %d, want 1", best)
	}
	if _, ok := pairTable([]pair{{key: "z"}}, inv); ok {
		t.Fatal("a table without known keys was paired")
	}
}

func TestInstallSFOHasItsSizeAndCategory(t *testing.T) {
	sfo := installSFO()
	if len(sfo) != 272 {
		t.Fatalf("%d bytes, want 272", len(sfo))
	}
	if !bytes.Contains(sfo, []byte("GD\x00")) || !bytes.Contains(sfo, []byte("BLJS10188\x00")) {
		t.Fatal("category or title ID missing")
	}
}

func folderOpener(root string) Opener {
	return func(rel string) (ReadAtCloser, int64, error) {
		f, err := os.Open(filepath.Join(root, filepath.FromSlash(rel)))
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

// TestRealDiscsGiveTheEnglishPatchBuild builds the English text from the
// player's own disc folders, named by TOX2_ENGLISH_JP and TOX2_ENGLISH_NA (the
// folders that contain PS3_GAME). TOX2_ENGLISH_SFO may name a PARAM.SFO the
// game wrote into its install folder, which must equal installSFO.
func TestRealDiscsGiveTheEnglishPatchBuild(t *testing.T) {
	jpRoot, naRoot := os.Getenv("TOX2_ENGLISH_JP"), os.Getenv("TOX2_ENGLISH_NA")
	if jpRoot == "" || naRoot == "" {
		t.Skip("TOX2_ENGLISH_JP and TOX2_ENGLISH_NA are not set")
	}
	if p := os.Getenv("TOX2_ENGLISH_SFO"); p != "" {
		want, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(installSFO(), want) {
			t.Fatal("installSFO differs from the game's install PARAM.SFO")
		}
	}
	jp, err := OpenJapanese(folderOpener(jpRoot))
	if err != nil {
		t.Fatal(err)
	}
	defer jp.Close()
	na, err := OpenNorthAmerican(folderOpener(naRoot))
	if err != nil {
		t.Fatal(err)
	}
	defer na.Close()
	p, err := Build(jp, na, nil)
	if err != nil {
		t.Fatal(err)
	}
	t.Logf("%d tables: %d values from the paired table, %d from others, %d kept Japanese",
		p.Stats.Tables, p.Stats.FromTwin, p.Stats.FromGlobal, p.Stats.KeptJP)
}
