package english

import (
	"archive/zip"
	"bytes"
	"encoding/binary"
	"errors"
	"io/fs"
	"os"
	"path/filepath"
	"testing"
	"testing/fstest"
)

// testPair returns an archive pair with one stored .SDBJPN table holding key.
func testPair(key, value string) (header, data []byte) {
	data = buildSDB([]pair{{key, value, true}, {"STR_NOT_DLC", "そのまま", true}})
	header = make([]byte, 0x28+entrySize)
	be := binary.BigEndian
	be.PutUint32(header[0x18:], 0x28-0x18) // the file array follows the fixed part
	be.PutUint32(header[0x1C:], 1)
	r := header[0x28:]
	be.PutUint64(r[0x00:], uint64(len(data)))
	be.PutUint64(r[0x08:], uint64(len(data)))
	copy(r[0x1C:], "SDBJPN")
	r[0x26] = 6
	return header, data
}

func TestTranslateDLCAppendsTheEnglishTable(t *testing.T) {
	const key = "STR_VALUE_ITEM_DLC_ITEM_107_NAME"
	header, data := testPair(key, "ルドガー")
	newHeader, newData, err := translateDLC(header, data)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(newData[:len(data)], data) {
		t.Fatal("the original data was changed")
	}
	h, err := parseHeader(newHeader)
	if err != nil {
		t.Fatal(err)
	}
	e := h.entry(0)
	if e.offset != uint64(len(data)) || e.length != e.compressed || int(e.offset+e.length) != len(newData) {
		t.Fatalf("entry %+v for data of %d bytes", e, len(newData))
	}
	got, err := parseSDB(newData[e.offset:])
	if err != nil {
		t.Fatal(err)
	}
	if got[0].value != dlcText[key] || got[1].value != "そのまま" {
		t.Fatalf("got %v", got)
	}
}

func TestDLCTextHasEveryKeyOnce(t *testing.T) {
	if len(dlcText) != 76 {
		t.Fatalf("%d keys, want 76", len(dlcText))
	}
	for k, v := range dlcText {
		if v == "" {
			t.Fatalf("%s has no English value", k)
		}
	}
}

func dlcSFO(category string) []byte {
	return buildSFO([]sfoParam{{"CATEGORY", category, 4}, {"TITLE_ID", dlcTitleID, 16}})
}

func TestOpenDLCRefusesEncryptedFiles(t *testing.T) {
	fsys := fstest.MapFS{
		"BLJS10188/PARAM.SFO":                  {Data: dlcSFO("GD")},
		"BLJS10188/USRDIR/107/FILEHEADER.EDAT": {Data: []byte("NPD\x00\x00\x00\x00\x04")},
		"BLJS10188/USRDIR/107/TLFILE.EDAT":     {Data: []byte("NPD\x00\x00\x00\x00\x04")},
	}
	if _, err := OpenDLC(fsys); !errors.Is(err, ErrEncrypted) {
		t.Fatalf("got %v, want ErrEncrypted", err)
	}
}

func TestOpenDLCRefusesADiscParamSFO(t *testing.T) {
	fsys := fstest.MapFS{
		"PARAM.SFO":                  {Data: dlcSFO("DG")},
		"USRDIR/107/FILEHEADER.EDAT": {Data: []byte("x")},
	}
	if _, err := OpenDLC(fsys); err == nil {
		t.Fatal("a disc PARAM.SFO was accepted")
	}
}

func TestOpenDLCRefusesAnUnknownPair(t *testing.T) {
	header, data := testPair("STR_X", "x")
	fsys := fstest.MapFS{
		"PARAM.SFO":                  {Data: dlcSFO("GD")},
		"USRDIR/107/FILEHEADER.EDAT": {Data: header},
		"USRDIR/107/TLFILE.EDAT":     {Data: data},
	}
	if _, err := OpenDLC(fsys); err == nil {
		t.Fatal("a pair with unknown hashes was accepted")
	}
}

func TestOpenDLCWithoutUSRDIR(t *testing.T) {
	if _, err := OpenDLC(fstest.MapFS{"PARAM.SFO": {Data: dlcSFO("GD")}}); err == nil {
		t.Fatal("a folder without USRDIR was accepted")
	}
}

func TestInstallDLCKeepsOtherFiles(t *testing.T) {
	hdd := t.TempDir()
	dir := DLCDir(hdd)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	other := filepath.Join(dir, "OTHER.DAT")
	if err := os.WriteFile(other, []byte("keep"), 0o644); err != nil {
		t.Fatal(err)
	}
	d := &DLC{Files: []DLCFile{{"USRDIR/107/TLFILE.EDAT", []byte("data")}}, params: dlcSFO("GD")}
	if err := InstallDLC(hdd, d); err != nil {
		t.Fatal(err)
	}
	for name, want := range map[string]string{"OTHER.DAT": "keep", "USRDIR/107/TLFILE.EDAT": "data"} {
		got, err := os.ReadFile(filepath.Join(dir, filepath.FromSlash(name)))
		if err != nil || string(got) != want {
			t.Fatalf("%s: %q %v", name, got, err)
		}
	}
	if _, err := os.Stat(filepath.Join(dir, "PARAM.SFO")); err != nil {
		t.Fatal(err)
	}
}

// TestRealDLC checks the DLC against real files: TOX2_DLC_ORIG names a folder
// with the decrypted original pairs (USRDIR/<number>/...) and TOX2_DLC_ZIP the
// DLC English patch's zip, whose PARAM.SFO, ICON0.PNG and PS3LOGO.DAT the
// original folder borrows.
func TestRealDLC(t *testing.T) {
	origDir, zipPath := os.Getenv("TOX2_DLC_ORIG"), os.Getenv("TOX2_DLC_ZIP")
	if origDir == "" || zipPath == "" {
		t.Skip("TOX2_DLC_ORIG and TOX2_DLC_ZIP are not set")
	}
	zr, err := zip.OpenReader(zipPath)
	if err != nil {
		t.Fatal(err)
	}
	defer zr.Close()
	fromZip, err := OpenDLC(zr)
	if err != nil {
		t.Fatal(err)
	}
	if len(fromZip.Packs) != len(dlcPairs) || fromZip.Translated != 0 {
		t.Fatalf("zip: %d packs, %d translated", len(fromZip.Packs), fromZip.Translated)
	}

	orig := fstest.MapFS{}
	err = fs.WalkDir(os.DirFS(origDir), ".", func(p string, de fs.DirEntry, err error) error {
		if err != nil || de.IsDir() {
			return err
		}
		data, err := os.ReadFile(filepath.Join(origDir, filepath.FromSlash(p)))
		orig[p] = &fstest.MapFile{Data: data}
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"PARAM.SFO", "ICON0.PNG", "PS3LOGO.DAT"} {
		data, err := readDLCFile(zr, "BLJS10188/"+name)
		if err != nil {
			t.Fatal(err)
		}
		orig[name] = &fstest.MapFile{Data: data}
	}
	fromOrig, err := OpenDLC(orig)
	if err != nil {
		t.Fatal(err)
	}
	if fromOrig.Translated != len(dlcPairs) {
		t.Fatalf("%d of %d pairs translated", fromOrig.Translated, len(dlcPairs))
	}
	if len(fromOrig.Files) != len(fromZip.Files) {
		t.Fatalf("%d files, zip has %d", len(fromOrig.Files), len(fromZip.Files))
	}
	for i := range fromOrig.Files {
		a, b := fromOrig.Files[i], fromZip.Files[i]
		if a.Path != b.Path || !bytes.Equal(a.Data, b.Data) {
			t.Fatalf("%s differs from the zip's %s", a.Path, b.Path)
		}
	}
}
