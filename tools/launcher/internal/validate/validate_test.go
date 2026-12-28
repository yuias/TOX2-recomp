package validate

import (
	"bytes"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
)

const testTitleID = "BLJS10188"

// buildSFO hand-builds a PARAM.SFO with text entries in the given order, laid
// out like the real files: index, key table, data table with 4-byte aligned
// capacities.
func buildSFO(entries [][2]string) []byte {
	var keys, vals bytes.Buffer
	index := make([]byte, 0, len(entries)*sfoIndexSize)
	for _, e := range entries {
		capacity := (len(e[1]) + 1 + 3) &^ 3
		index = binary.LittleEndian.AppendUint16(index, uint16(keys.Len()))
		index = binary.LittleEndian.AppendUint16(index, sfoFormatUTF8)
		index = binary.LittleEndian.AppendUint32(index, uint32(len(e[1])+1))
		index = binary.LittleEndian.AppendUint32(index, uint32(capacity))
		index = binary.LittleEndian.AppendUint32(index, uint32(vals.Len()))
		keys.WriteString(e[0])
		keys.WriteByte(0)
		vals.WriteString(e[1])
		vals.Write(make([]byte, capacity-len(e[1])))
	}
	keyTable := sfoHeaderSize + len(index)
	for keys.Len()%4 != 0 {
		keys.WriteByte(0)
	}
	dataTable := keyTable + keys.Len()

	out := append([]byte{}, sfoMagic...)
	out = binary.LittleEndian.AppendUint32(out, 0x101)
	out = binary.LittleEndian.AppendUint32(out, uint32(keyTable))
	out = binary.LittleEndian.AppendUint32(out, uint32(dataTable))
	out = binary.LittleEndian.AppendUint32(out, uint32(len(entries)))
	out = append(out, index...)
	out = append(out, keys.Bytes()...)
	return append(out, vals.Bytes()...)
}

func randomBytes(t *testing.T, n int) []byte {
	t.Helper()
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		t.Fatal(err)
	}
	return b
}

func pinOf(b []byte) pins.FilePin {
	sum := sha256.Sum256(b)
	return pins.FilePin{Size: int64(len(b)), SHA256: hex.EncodeToString(sum[:])}
}

func writeFile(t *testing.T, path string, data []byte) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, data, 0o644); err != nil {
		t.Fatal(err)
	}
}

// fixture is a synthetic disc folder and PUP with a test-only target. No real
// game file is involved.
type fixture struct {
	gameDir, pup, hddDir string
	target               pins.Target
	eboot, pupData       []byte
}

func newFixture(t *testing.T, root string) *fixture {
	t.Helper()
	f := &fixture{
		gameDir: filepath.Join(root, "disc"),
		pup:     filepath.Join(root, "PS3UPDAT.PUP"),
		hddDir:  filepath.Join(root, "appdata", "tox2", "hdd"),
		eboot:   randomBytes(t, 3000),
		pupData: randomBytes(t, 5000),
	}
	f.target = pins.Target{TitleID: testTitleID, EbootBin: pinOf(f.eboot), Pup: pinOf(f.pupData)}
	writeFile(t, filepath.Join(f.gameDir, "PS3_GAME", "PARAM.SFO"),
		buildSFO([][2]string{{"CATEGORY", "DG"}, {"TITLE_ID", testTitleID}, {"VERSION", "01.00"}}))
	writeFile(t, filepath.Join(f.gameDir, "PS3_GAME", "USRDIR", "EBOOT.BIN"), f.eboot)
	writeFile(t, f.pup, f.pupData)
	return f
}

func (f *fixture) check(t *testing.T) ([]Problem, *recordingProgress) {
	t.Helper()
	p := &recordingProgress{}
	return Check(FolderDisc(f.gameDir), f.pup, f.hddDir, f.target, p), p
}

// recordingProgress is a ui.Progress that keeps what it was told.
type recordingProgress struct {
	mu        sync.Mutex
	steps     []string
	lastBytes [2]int64
	opened    int
	closed    int
}

func (r *recordingProgress) Step(name string) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.steps = append(r.steps, name)
	r.opened++
}

func (r *recordingProgress) Bytes(done, total int64) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.lastBytes = [2]int64{done, total}
}

func (r *recordingProgress) Count(done, total int) {}
func (r *recordingProgress) Warn(msg string)       {}

func (r *recordingProgress) Done() {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.closed++
}

func requireProblem(t *testing.T, problems []Problem, pathSuffix, messagePart string) {
	t.Helper()
	for _, p := range problems {
		if strings.HasSuffix(p.Path, pathSuffix) && strings.Contains(p.Message, messagePart) {
			return
		}
	}
	t.Fatalf("no problem for %q containing %q in %+v", pathSuffix, messagePart, problems)
}

func TestValidInputsPass(t *testing.T) {
	f := newFixture(t, t.TempDir())
	problems, p := f.check(t)
	if len(problems) != 0 {
		t.Fatalf("unexpected problems: %+v", problems)
	}
	if p.opened != 2 || p.closed != 2 {
		t.Errorf("progress steps opened %d closed %d, want 2 and 2 (%v)", p.opened, p.closed, p.steps)
	}
	if want := [2]int64{int64(len(f.pupData)), int64(len(f.pupData))}; p.lastBytes != want {
		t.Errorf("last byte progress = %v, want %v", p.lastBytes, want)
	}
}

func TestSFOTitleID(t *testing.T) {
	strs, err := parseSFOStrings(buildSFO([][2]string{{"TITLE", "Tales"}, {"TITLE_ID", "BLJS10188"}}))
	if err != nil {
		t.Fatal(err)
	}
	if strs["TITLE_ID"] != "BLJS10188" || strs["TITLE"] != "Tales" {
		t.Errorf("parsed %v", strs)
	}

	f := newFixture(t, t.TempDir())
	writeFile(t, filepath.Join(f.gameDir, "PS3_GAME", "PARAM.SFO"),
		buildSFO([][2]string{{"TITLE_ID", "BLUS12345"}}))
	problems, _ := f.check(t)
	if len(problems) != 1 {
		t.Fatalf("problems = %+v, want exactly one", problems)
	}
	requireProblem(t, problems, "PARAM.SFO", "BLUS12345")
}

func TestSFOTruncated(t *testing.T) {
	full := buildSFO([][2]string{{"TITLE_ID", testTitleID}})
	for _, n := range []int{0, 10, sfoHeaderSize, sfoHeaderSize + 8, len(full) - 8} {
		if _, err := parseSFOStrings(full[:n]); err == nil {
			t.Errorf("a file cut to %d of %d bytes parsed without error", n, len(full))
		}
	}

	badMagic := append([]byte{}, full...)
	badMagic[1] = 'X'
	if _, err := parseSFOStrings(badMagic); err == nil {
		t.Error("bad magic parsed without error")
	}

	hugeCount := append([]byte{}, full...)
	binary.LittleEndian.PutUint32(hugeCount[16:], 0xffffffff)
	if _, err := parseSFOStrings(hugeCount); err == nil {
		t.Error("an entry count larger than the file parsed without error")
	}

	// The data offset points far outside the file; the sum must not wrap.
	farData := append([]byte{}, full...)
	binary.LittleEndian.PutUint32(farData[sfoHeaderSize+12:], 0xfffffff0)
	if _, err := parseSFOStrings(farData); err == nil {
		t.Error("a data offset outside the file parsed without error")
	}

	f := newFixture(t, t.TempDir())
	writeFile(t, filepath.Join(f.gameDir, "PS3_GAME", "PARAM.SFO"), full[:len(full)-8])
	problems, _ := f.check(t)
	requireProblem(t, problems, "PARAM.SFO", "not valid")
}

func TestWrongEbootHash(t *testing.T) {
	f := newFixture(t, t.TempDir())
	other := append([]byte{}, f.eboot...)
	other[100] ^= 0xff
	writeFile(t, filepath.Join(f.gameDir, "PS3_GAME", "USRDIR", "EBOOT.BIN"), other)
	problems, _ := f.check(t)
	if len(problems) != 1 {
		t.Fatalf("problems = %+v, want exactly one", problems)
	}
	requireProblem(t, problems, "EBOOT.BIN", "not the BLJS10188 disc executable (it may be a game update)")
}

func TestWrongPupSize(t *testing.T) {
	f := newFixture(t, t.TempDir())
	writeFile(t, f.pup, f.pupData[:len(f.pupData)-1])
	problems, p := f.check(t)
	if len(problems) != 1 {
		t.Fatalf("problems = %+v, want exactly one", problems)
	}
	requireProblem(t, problems, "PS3UPDAT.PUP", "not the firmware 4.93")
	// A size mismatch is reported without hashing the file.
	for _, s := range p.steps {
		if strings.Contains(s, "PUP") {
			t.Errorf("the PUP was hashed after a size mismatch: %v", p.steps)
		}
	}
}

func TestMissingFiles(t *testing.T) {
	f := newFixture(t, t.TempDir())
	os.Remove(filepath.Join(f.gameDir, "PS3_GAME", "USRDIR", "EBOOT.BIN"))
	os.Remove(f.pup)
	problems, _ := f.check(t)
	requireProblem(t, problems, "EBOOT.BIN", "was not found")
	requireProblem(t, problems, "PS3UPDAT.PUP", "was not found")

	f.gameDir = filepath.Join(filepath.Dir(f.gameDir), "missing")
	problems, _ = f.check(t)
	requireProblem(t, problems, "missing", "does not exist")
}

func TestGameDirContainsHddDir(t *testing.T) {
	root := t.TempDir()
	f := newFixture(t, root)

	f.hddDir = filepath.Join(f.gameDir, "x", "tox2", "hdd")
	problems, _ := f.check(t)
	requireProblem(t, problems, "disc", "contains the save data location")

	// The comparison ignores case.
	f.hddDir = strings.ToUpper(f.hddDir)
	problems, _ = f.check(t)
	requireProblem(t, problems, "disc", "contains the save data location")

	f.hddDir = f.gameDir
	problems, _ = f.check(t)
	requireProblem(t, problems, "disc", "contains the save data location")

	// A sibling whose name starts with the game dir's name is not inside it.
	f.hddDir = f.gameDir + "2"
	problems, _ = f.check(t)
	if len(problems) != 0 {
		t.Errorf("sibling directory refused: %+v", problems)
	}

	f.hddDir = filepath.Join(root, "x", "tox2", "hdd")
	problems, _ = f.check(t)
	if len(problems) != 0 {
		t.Errorf("sibling directory refused: %+v", problems)
	}
}

func TestGameDirNotWritable(t *testing.T) {
	f := newFixture(t, t.TempDir())
	denyCreate(t, f.gameDir)
	problems, _ := f.check(t)
	if len(problems) != 1 {
		t.Fatalf("problems = %+v, want exactly one", problems)
	}
	requireProblem(t, problems, "disc", "cannot write")
}

func TestExistingTox2DirIsTheWriteProbe(t *testing.T) {
	f := newFixture(t, t.TempDir())
	tox2 := filepath.Join(f.gameDir, "tox2-pvp")
	if err := os.MkdirAll(tox2, 0o755); err != nil {
		t.Fatal(err)
	}
	denyCreate(t, tox2)
	problems, _ := f.check(t)
	if len(problems) != 1 {
		t.Fatalf("problems = %+v, want exactly one", problems)
	}
	requireProblem(t, problems, "disc", "tox2")
}

func TestRunningGameIsRefused(t *testing.T) {
	f := newFixture(t, t.TempDir())
	exe := filepath.Join(f.gameDir, "tox2-pvp", "bin", "tox2_game.exe")
	writeFile(t, exe, []byte("not a real exe"))

	problems, _ := f.check(t)
	if len(problems) != 0 {
		t.Fatalf("an installed exe that is not running was refused: %+v", problems)
	}

	release := lockForRun(t, exe)
	defer release()
	problems, _ = f.check(t)
	requireProblem(t, problems, "tox2_game.exe", "close it")
}

func TestJapanesePathAccepted(t *testing.T) {
	f := newFixture(t, filepath.Join(t.TempDir(), "テイルズ"))
	problems, _ := f.check(t)
	if len(problems) != 0 {
		t.Fatalf("unexpected problems: %+v", problems)
	}
}

func TestAllProblemsReported(t *testing.T) {
	f := newFixture(t, t.TempDir())
	writeFile(t, filepath.Join(f.gameDir, "PS3_GAME", "PARAM.SFO"),
		buildSFO([][2]string{{"TITLE_ID", "BLUS12345"}}))
	writeFile(t, filepath.Join(f.gameDir, "PS3_GAME", "USRDIR", "EBOOT.BIN"), randomBytes(t, len(f.eboot)))
	writeFile(t, f.pup, randomBytes(t, len(f.pupData)))
	f.hddDir = filepath.Join(f.gameDir, "tox2", "hdd")
	denyCreate(t, f.gameDir)

	problems, _ := f.check(t)
	if len(problems) != 5 {
		t.Fatalf("problems = %+v, want 5", problems)
	}
	requireProblem(t, problems, "PARAM.SFO", "BLUS12345")
	requireProblem(t, problems, "EBOOT.BIN", "not the BLJS10188")
	requireProblem(t, problems, "PS3UPDAT.PUP", "not the firmware 4.93")
	requireProblem(t, problems, "disc", "contains the save data location")
	requireProblem(t, problems, "disc", "cannot write")
}

// imageDisc stands for a disc image: the disc's files come from memory, and the
// game is placed next to the image file.
func imageDisc(t *testing.T, root string, files map[string][]byte) Disc {
	t.Helper()
	image := filepath.Join(root, "images", "game.iso")
	writeFile(t, image, []byte("image"))
	return Disc{Path: image, Root: filepath.Dir(image), Image: true, Open: func(rel string) (io.ReadCloser, int64, error) {
		data, ok := files[rel]
		if !ok {
			return nil, 0, fs.ErrNotExist
		}
		return io.NopCloser(bytes.NewReader(data)), int64(len(data)), nil
	}}
}

func TestImageDiscIsCheckedLikeAFolder(t *testing.T) {
	root := t.TempDir()
	f := newFixture(t, root)
	sfo := buildSFO([][2]string{{"TITLE_ID", testTitleID}})
	disc := imageDisc(t, root, map[string][]byte{"PS3_GAME/PARAM.SFO": sfo, "PS3_GAME/USRDIR/EBOOT.BIN": f.eboot})
	if problems := Check(disc, f.pup, f.hddDir, f.target, &recordingProgress{}); len(problems) != 0 {
		t.Fatalf("unexpected problems: %+v", problems)
	}

	disc = imageDisc(t, root, map[string][]byte{"PS3_GAME/PARAM.SFO": sfo, "PS3_GAME/USRDIR/EBOOT.BIN": f.pupData})
	problems := Check(disc, f.pup, f.hddDir, f.target, &recordingProgress{})
	if len(problems) != 1 || !strings.Contains(problems[0].Message, "EBOOT.BIN is not") ||
		problems[0].Path != filepath.Join(root, "images", "game.iso", "PS3_GAME", "USRDIR", "EBOOT.BIN") {
		t.Errorf("wrong EBOOT.BIN in the image: %+v", problems)
	}
}
