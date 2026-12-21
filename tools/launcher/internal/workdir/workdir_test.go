package workdir

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
)

// deadPID is a valid-looking PID that no process has: Windows PIDs are
// multiples of 4 and far below this, and Unix pid_max is at most 2^22.
const deadPID = "2147483644"

// absRoot is a fixed absolute prefix for paths that are only parsed, never
// created.
func absRoot() string {
	if runtime.GOOS == "windows" {
		return testDrive() + `\`
	}
	return "/"
}

// testDrive returns the drive that holds the temporary directory.
func testDrive() string { return filepath.VolumeName(os.TempDir()) }

func usageMessage(t *testing.T, err error) string {
	t.Helper()
	var ue *ui.UsageError
	if !errors.As(err, &ue) {
		t.Fatalf("error %v is not a usage error", err)
	}
	return ue.Msg
}

func TestRejectsNonASCII(t *testing.T) {
	_, err := Resolve(absRoot() + "テイルズ")
	if msg := usageMessage(t, err); !strings.Contains(msg, "ASCII") {
		t.Errorf("message %q does not name the reason", msg)
	}
}

func TestRejectsSpace(t *testing.T) {
	_, err := Resolve(absRoot() + "a b")
	if msg := usageMessage(t, err); !strings.Contains(msg, "space") {
		t.Errorf("message %q does not name the reason", msg)
	}
}

func TestRejectsTooLong(t *testing.T) {
	root := absRoot()
	ok := root + strings.Repeat("a", 90-len(root))
	if d, err := Resolve(ok); err != nil || d.Root != ok {
		t.Errorf("90 characters: got %q, %v; want it accepted", d.Root, err)
	}
	_, err := Resolve(ok + "a")
	if msg := usageMessage(t, err); !strings.Contains(msg, "91") || !strings.Contains(msg, "90") {
		t.Errorf("message %q does not name the length and the limit", msg)
	}
}

func TestBudgetFromLongestRelPath(t *testing.T) {
	if Budget != 90 {
		t.Errorf("Budget = %d, want 90", Budget)
	}
}

func TestRejectsVolumeRoot(t *testing.T) {
	_, err := Resolve(absRoot())
	usageMessage(t, err)
}

func TestDefaultFallsBackWhenLocalAppDataIsNonASCII(t *testing.T) {
	if runtime.GOOS != "windows" {
		t.Skip("the default location comes from LOCALAPPDATA on Windows")
	}
	drive := testDrive()
	t.Setenv("SystemDrive", drive)
	fallback := drive + `\tox2-launcher\w`
	setAppData := func(rel string) { t.Setenv("LOCALAPPDATA", drive+rel) }

	setAppData(`\Users\テイルズ\AppData\Local`)
	if d, err := Resolve(""); err != nil || d.Root != fallback {
		t.Errorf("non-ASCII LOCALAPPDATA: got %q, %v; want %q", d.Root, err, fallback)
	}
	setAppData(`\Users\example\AppData\Local`)
	want := drive + `\Users\example\AppData\Local\tox2-launcher\w`
	if d, err := Resolve(""); err != nil || d.Root != want {
		t.Errorf("usable LOCALAPPDATA: got %q, %v; want %q", d.Root, err, want)
	}
	setAppData(`\Users\a user\AppData\Local`)
	if d, err := Resolve(""); err != nil || d.Root != fallback {
		t.Errorf("space in LOCALAPPDATA: got %q, %v; want %q", d.Root, err, fallback)
	}
	setAppData(`\` + strings.Repeat("a", 80))
	if d, err := Resolve(""); err != nil || d.Root != fallback {
		t.Errorf("long LOCALAPPDATA: got %q, %v; want %q", d.Root, err, fallback)
	}
}

func TestSecondLockFails(t *testing.T) {
	d := Dir{Root: filepath.Join(t.TempDir(), "w")}
	unlock, err := d.Lock()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := d.Lock(); !errors.Is(err, ErrLocked) {
		t.Errorf("second Lock: got %v, want ErrLocked", err)
	}
	unlock()
	unlock() // releasing twice is harmless
	unlock2, err := d.Lock()
	if err != nil {
		t.Fatalf("Lock after unlock: %v", err)
	}
	unlock2()
	if _, err := os.Stat(d.lockPath()); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("lock file still exists after unlock: %v", err)
	}
}

func TestStaleLockTakenOver(t *testing.T) {
	for name, content := range map[string]string{
		"dead pid":  deadPID + "\n",
		"empty":     "",
		"not a pid": "garbage",
	} {
		t.Run(name, func(t *testing.T) {
			d := Dir{Root: t.TempDir()}
			if err := d.claim(); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(d.lockPath(), []byte(content), 0o666); err != nil {
				t.Fatal(err)
			}
			unlock, err := d.Lock()
			if err != nil {
				t.Fatalf("Lock: %v", err)
			}
			defer unlock()
			got, err := os.ReadFile(d.lockPath())
			if err != nil {
				t.Fatal(err)
			}
			if want := strings.TrimSpace(string(got)); want != strconv.Itoa(os.Getpid()) {
				t.Errorf("lock holds %q, want this process's PID", want)
			}
		})
	}
}

func TestLockRefusesForeignDirectory(t *testing.T) {
	root := t.TempDir()
	if err := os.WriteFile(filepath.Join(root, "photo.jpg"), []byte("x"), 0o666); err != nil {
		t.Fatal(err)
	}
	d := Dir{Root: root}
	if _, err := d.Lock(); err == nil || errors.Is(err, ErrLocked) {
		t.Errorf("Lock on a foreign folder: got %v, want a refusal", err)
	}
	if err := d.Remove(); err == nil {
		t.Error("Remove on a foreign folder succeeded")
	}
	if _, err := os.Stat(filepath.Join(root, "photo.jpg")); err != nil {
		t.Errorf("foreign file was touched: %v", err)
	}
}

func TestFolderWithLauncherFileNamesIsStillForeign(t *testing.T) {
	root := t.TempDir()
	if err := os.WriteFile(filepath.Join(root, "state.json"), []byte("{}"), 0o666); err != nil {
		t.Fatal(err)
	}
	d := Dir{Root: root}
	if err := d.Remove(); err == nil {
		t.Error("Remove on a folder without the marker succeeded")
	}
	if _, err := os.Stat(filepath.Join(root, "state.json")); err != nil {
		t.Errorf("foreign file was touched: %v", err)
	}
}

func TestStateResetOnCommitChange(t *testing.T) {
	d := Dir{Root: t.TempDir()}
	s, err := d.LoadState("c1", "e1")
	if err != nil {
		t.Fatal(err)
	}
	if s.Done("fetch:llvm") {
		t.Fatal("fresh state has a finished step")
	}
	for _, step := range []string{"fetch:llvm", "build", "build"} {
		if err := s.MarkDone(step); err != nil {
			t.Fatal(err)
		}
	}

	again, err := d.LoadState("c1", "e1")
	if err != nil {
		t.Fatal(err)
	}
	if !again.Done("fetch:llvm") || !again.Done("build") || again.Done("other") {
		t.Error("steps were not kept for the same commit and EBOOT")
	}

	for name, args := range map[string][2]string{"commit": {"c2", "e1"}, "eboot": {"c1", "e2"}} {
		other, err := d.LoadState(args[0], args[1])
		if err != nil {
			t.Fatal(err)
		}
		if other.Done("fetch:llvm") {
			t.Errorf("steps survived a %s change", name)
		}
	}

	// After the reset, the next MarkDone saves the new identity only.
	reset, _ := d.LoadState("c2", "e1")
	if err := reset.MarkDone("x"); err != nil {
		t.Fatal(err)
	}
	if old, _ := d.LoadState("c1", "e1"); old.Done("fetch:llvm") {
		t.Error("old steps came back after the state was rewritten")
	}
	if cur, _ := d.LoadState("c2", "e1"); !cur.Done("x") || cur.Done("fetch:llvm") {
		t.Error("rewritten state is wrong")
	}
}

func TestStateCorruptFileStartsEmpty(t *testing.T) {
	d := Dir{Root: t.TempDir()}
	if err := os.WriteFile(d.statePath(), []byte("{not json"), 0o666); err != nil {
		t.Fatal(err)
	}
	s, err := d.LoadState("c", "e")
	if err != nil {
		t.Fatal(err)
	}
	if s.Done("x") {
		t.Error("corrupt file produced a finished step")
	}
	if err := s.MarkDone("x"); err != nil {
		t.Fatal(err)
	}
}

func TestStateMarkDoneConcurrent(t *testing.T) {
	d := Dir{Root: t.TempDir()}
	s, _ := d.LoadState("c", "e")
	errs := make(chan error, 8)
	for i := range 8 {
		go func() { errs <- s.MarkDone(string(rune('a' + i))) }()
	}
	for range 8 {
		if err := <-errs; err != nil {
			t.Fatal(err)
		}
	}
	reloaded, _ := d.LoadState("c", "e")
	for i := range 8 {
		if !reloaded.Done(string(rune('a' + i))) {
			t.Errorf("step %c was lost", 'a'+i)
		}
	}
}

func TestCheckSpace(t *testing.T) {
	const gib = 1 << 30
	vol := func(table map[string]struct {
		id   string
		free uint64
	}) volumeInfoFunc {
		return func(path string) (string, uint64, error) {
			v, ok := table[filepath.Base(path)]
			if !ok {
				return "", 0, errors.New("unknown path " + path)
			}
			return v.id, v.free, nil
		}
	}
	type v = struct {
		id   string
		free uint64
	}
	workNeed := uint64(WorkPeak) + uint64(WorkPeak)/10
	outNeed := uint64(OutputSize) + uint64(OutputSize)/10

	existing := t.TempDir()
	work := filepath.Join(existing, "work")
	game := filepath.Join(existing, "game")
	if err := os.Mkdir(work, 0o777); err != nil {
		t.Fatal(err)
	}
	if err := os.Mkdir(game, 0o777); err != nil {
		t.Fatal(err)
	}

	tests := []struct {
		name    string
		table   map[string]v
		wantErr string
	}{
		{"separate volumes enough", map[string]v{"work": {"a", workNeed}, "game": {"b", outNeed}}, ""},
		{"work volume short", map[string]v{"work": {"a", workNeed - 1}, "game": {"b", 100 * gib}}, "work directory"},
		{"game volume short", map[string]v{"work": {"a", 100 * gib}, "game": {"b", outNeed - 1}}, "game folder"},
		{"same volume needs the sum", map[string]v{"work": {"a", workNeed}, "game": {"a", workNeed}}, "and the game folder"},
		{"same volume enough", map[string]v{"work": {"a", workNeed + outNeed}, "game": {"a", workNeed + outNeed}}, ""},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			err := checkSpace(work, game, vol(tc.table))
			switch {
			case tc.wantErr == "" && err != nil:
				t.Errorf("unexpected error: %v", err)
			case tc.wantErr != "" && (err == nil || !strings.Contains(err.Error(), tc.wantErr)):
				t.Errorf("error %v does not contain %q", err, tc.wantErr)
			}
		})
	}
}

func TestVolumeInfoOfMissingDirectory(t *testing.T) {
	missing := filepath.Join(t.TempDir(), "not", "created", "yet")
	id, free, err := volumeInfo(existingAncestor(missing))
	if err != nil {
		t.Fatal(err)
	}
	if id == "" || free == 0 {
		t.Errorf("volumeInfo = %q, %d", id, free)
	}
}

// inputFixture returns a source file of random-looking bytes and its pin.
func inputFixture(t *testing.T, dir, name string) (string, pins.FilePin) {
	t.Helper()
	data := make([]byte, 3<<20+17)
	x := uint32(12345)
	for i := range data {
		x = x*1664525 + 1013904223
		data[i] = byte(x >> 24)
	}
	path := filepath.Join(dir, name)
	if err := os.WriteFile(path, data, 0o666); err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(data)
	return path, pins.FilePin{Size: int64(len(data)), SHA256: hex.EncodeToString(sum[:])}
}

type nullProgress struct{}

func (nullProgress) Step(string)      {}
func (nullProgress) Bytes(_, _ int64) {}
func (nullProgress) Count(_, _ int)   {}
func (nullProgress) Warn(string)      {}
func (nullProgress) Done()            {}

func TestCopyInputsCopiesAndVerifies(t *testing.T) {
	src := t.TempDir()
	eboot, ebootPin := inputFixture(t, src, "EBOOT.BIN")
	pup, pupPin := inputFixture(t, src, "PS3UPDAT.PUP")
	d := Dir{Root: filepath.Join(t.TempDir(), "w")}
	target := pins.Target{EbootBin: ebootPin, Pup: pupPin}
	if err := d.CopyInputs(OpenFile(eboot), pup, target, nullProgress{}); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"EBOOT.BIN", "PS3UPDAT.PUP"} {
		want, _ := os.ReadFile(filepath.Join(src, name))
		got, err := os.ReadFile(d.inputPath(name))
		if err != nil || !bytes.Equal(got, want) {
			t.Errorf("%s was not copied correctly: %v", name, err)
		}
	}
	if _, err := os.Stat(d.inputPath("EBOOT.BIN.part")); err == nil {
		t.Error("a .part file was left behind")
	}
}

func TestCopyInputsHashChecked(t *testing.T) {
	src := t.TempDir()
	eboot, pin := inputFixture(t, src, "EBOOT.BIN")
	pup, pupPin := inputFixture(t, src, "PS3UPDAT.PUP")
	d := Dir{Root: filepath.Join(t.TempDir(), "w")}
	target := pins.Target{EbootBin: pin, Pup: pupPin}

	// A good copy exists first, so the test also shows that a stale target is removed.
	if err := d.CopyInputs(OpenFile(eboot), pup, target, nullProgress{}); err != nil {
		t.Fatal(err)
	}

	data, _ := os.ReadFile(eboot)
	data[len(data)/2] ^= 0xff
	if err := os.WriteFile(eboot, data, 0o666); err != nil {
		t.Fatal(err)
	}
	err := d.CopyInputs(OpenFile(eboot), pup, target, nullProgress{})
	if err == nil {
		t.Fatal("a corrupted source was accepted")
	}
	for _, name := range []string{"EBOOT.BIN", "EBOOT.BIN.part"} {
		if _, err := os.Stat(d.inputPath(name)); !errors.Is(err, os.ErrNotExist) {
			t.Errorf("%s exists after a failed copy: %v", name, err)
		}
	}

	// A different size is refused before anything is read.
	if err := os.WriteFile(eboot, data[:len(data)-1], 0o666); err != nil {
		t.Fatal(err)
	}
	if err := d.CopyInputs(OpenFile(eboot), pup, target, nullProgress{}); err == nil {
		t.Error("a truncated source was accepted")
	}
}

func TestCopyInputsLeavesSourceAttributes(t *testing.T) {
	src := t.TempDir()
	eboot, ebootPin := inputFixture(t, src, "EBOOT.BIN")
	pup, pupPin := inputFixture(t, src, "PS3UPDAT.PUP")
	for _, p := range []string{eboot, pup} {
		if err := os.Chmod(p, 0o444); err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { os.Chmod(p, 0o666) })
	}
	d := Dir{Root: filepath.Join(t.TempDir(), "w")}
	if err := d.Prepare(); err != nil {
		t.Fatal(err)
	}
	if err := d.CopyInputs(OpenFile(eboot), pup, pins.Target{EbootBin: ebootPin, Pup: pupPin}, nullProgress{}); err != nil {
		t.Fatal(err)
	}
	// Deleting the copies must not touch the originals' attributes.
	if err := d.Remove(); err != nil {
		t.Fatal(err)
	}
	for _, p := range []string{eboot, pup} {
		info, err := os.Stat(p)
		if err != nil {
			t.Fatal(err)
		}
		if info.Mode().Perm()&0o200 != 0 {
			t.Errorf("%s lost its read-only attribute", p)
		}
	}
}

func TestPrepareAndRemoveReadOnlyTree(t *testing.T) {
	d := Dir{Root: filepath.Join(t.TempDir(), "w")}
	if err := d.Prepare(); err != nil {
		t.Fatal(err)
	}
	for _, dir := range []string{d.Downloads(), d.Tools(), d.Inputs(), d.Tmp(), d.logsDir()} {
		if info, err := os.Stat(dir); err != nil || !info.IsDir() {
			t.Errorf("%s was not created: %v", dir, err)
		}
	}
	if info, err := os.Stat(d.GitConfig()); err != nil || info.Size() != 0 {
		t.Errorf("gitconfig is missing or not empty: %v", err)
	}

	// Git writes its pack files read-only.
	pack := filepath.Join(d.Src(), ".git", "objects", "pack", "x.pack")
	if err := os.MkdirAll(filepath.Dir(pack), 0o777); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(pack, []byte("x"), 0o444); err != nil {
		t.Fatal(err)
	}
	if err := d.Remove(); err != nil {
		t.Fatalf("Remove: %v", err)
	}
	if _, err := os.Stat(d.Root); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("work directory still exists: %v", err)
	}
	if err := d.Remove(); err != nil {
		t.Errorf("Remove of a missing directory: %v", err)
	}
}
