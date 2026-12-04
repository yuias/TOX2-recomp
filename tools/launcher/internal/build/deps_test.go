package build

import (
	"archive/zip"
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"testing"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/workdir"
)

type nopProgress struct{}

func (nopProgress) Step(string)        {}
func (nopProgress) Bytes(int64, int64) {}
func (nopProgress) Count(int, int)     {}
func (nopProgress) Warn(string)        {}
func (nopProgress) Done()              {}

const repoRoot = "../../../../"

func readRepoFile(t *testing.T, rel string) string {
	t.Helper()
	b, err := os.ReadFile(filepath.Join(repoRoot, filepath.FromSlash(rel)))
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

func TestParsePinsFromRepoFiles(t *testing.T) {
	src, err := filepath.Abs(repoRoot)
	if err != nil {
		t.Fatal(err)
	}
	ff, err := readFFmpegPin(src)
	if err != nil {
		t.Fatal(err)
	}
	if !regexp.MustCompile(`^[0-9][0-9.]*$`).MatchString(ff.Tag) {
		t.Errorf("FFmpeg tag %q", ff.Tag)
	}
	if !regexp.MustCompile(`^[A-Za-z0-9._-]+\.zip$`).MatchString(ff.Asset) {
		t.Errorf("FFmpeg asset %q", ff.Asset)
	}
	if !regexp.MustCompile(`^[0-9a-f]{64}$`).MatchString(ff.SHA256) {
		t.Errorf("FFmpeg SHA-256 %q", ff.SHA256)
	}
	gi, err := readGameInputPin(src)
	if err != nil {
		t.Fatal(err)
	}
	if !regexp.MustCompile(`^[0-9]+\.[0-9]+\.[0-9]+$`).MatchString(gi.Version) {
		t.Errorf("GameInput version %q", gi.Version)
	}
	if !regexp.MustCompile(`^[0-9a-f]{64}$`).MatchString(gi.SHA256) {
		t.Errorf("GameInput SHA-256 %q", gi.SHA256)
	}
}

const (
	testTag     = "9.9"
	testAsset   = "ffmpeg-9.9-test_build-shared.zip"
	testVersion = "1.2.3"
)

func zipOf(t *testing.T, files map[string]string) (data []byte, sum string) {
	t.Helper()
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)
	for name, content := range files {
		w, err := zw.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write([]byte(content)); err != nil {
			t.Fatal(err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	h := sha256.Sum256(buf.Bytes())
	return buf.Bytes(), hex.EncodeToString(h[:])
}

func ffmpegFiles(prefix string) map[string]string {
	return map[string]string{
		prefix + "bin/avcodec-99.dll":           "dll",
		prefix + "include/libavcodec/avcodec.h": "header",
		prefix + "LICENSE":                      "licence",
	}
}

func gameInputFiles() map[string]string {
	return map[string]string{
		"native/include/GameInput.h":   "h",
		"native/lib/x64/GameInput.lib": "lib",
		"LICENSE.txt":                  "l",
		"NOTICE.txt":                   "n",
		"redist/GameInputRedist.msi":   "msi",
	}
}

// fakeRepo is a server for both downloads and a source tree whose pin files
// refer to it.
type fakeRepo struct {
	src      string
	work     workdir.Dir
	mu       sync.Mutex
	requests []string
	payload  map[string][]byte // URL path -> body
}

func (r *fakeRepo) count() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	return len(r.requests)
}

// newFakeRepo starts a local TLS server and writes pin files that match the
// archives it serves. ffmpegZip and gameInputZip are the served bodies; the
// pins hold the hash of ffmpegPinned and gameInputPinned, which differ from
// them in the mismatch test.
func newFakeRepo(t *testing.T, ffmpegZip, gameInputZip, ffmpegPinned, gameInputPinned []byte) *fakeRepo {
	t.Helper()
	r := &fakeRepo{
		src:  t.TempDir(),
		work: workdir.Dir{Root: filepath.Join(t.TempDir(), "w")},
		payload: map[string][]byte{
			"/gyan/" + testTag + "/" + testAsset:                                       ffmpegZip,
			"/nuget/" + testVersion + "/microsoft.gameinput." + testVersion + ".nupkg": gameInputZip,
		},
	}
	srv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, req *http.Request) {
		r.mu.Lock()
		r.requests = append(r.requests, req.URL.Path)
		body, ok := r.payload[req.URL.Path]
		r.mu.Unlock()
		if !ok {
			http.NotFound(w, req)
			return
		}
		w.Write(body)
	}))
	// The downloader uses the default transport, so a test that talks to a
	// local TLS server must trust its certificate there.
	oldTransport, oldFF, oldGI := http.DefaultTransport, ffmpegReleaseBase, gameInputBase
	http.DefaultTransport = srv.Client().Transport
	ffmpegReleaseBase, gameInputBase = srv.URL+"/gyan", srv.URL+"/nuget"
	t.Cleanup(func() {
		srv.Close()
		http.DefaultTransport, ffmpegReleaseBase, gameInputBase = oldTransport, oldFF, oldGI
	})

	hex256 := func(b []byte) string { h := sha256.Sum256(b); return hex.EncodeToString(h[:]) }
	// Upper case in the first pin checks that the value is normalised.
	writePins(t, r.src, `set(TOX2_FFMPEG_RELEASE_TAG "`+testTag+`")
set(TOX2_FFMPEG_ASSET "`+testAsset+`")
set(TOX2_FFMPEG_SHA256 "`+strings.ToUpper(hex256(ffmpegPinned))+`")
`, `set(TOX2_GAMEINPUT_VERSION "`+testVersion+`")
set( TOX2_GAMEINPUT_SHA256   "`+hex256(gameInputPinned)+`" )
`)
	return r
}

func writePins(t *testing.T, src, ffmpeg, gameInput string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Join(src, "cmake"), 0o755); err != nil {
		t.Fatal(err)
	}
	for name, text := range map[string]string{"ffmpeg.cmake": ffmpeg, "gameinput.cmake": gameInput} {
		if err := os.WriteFile(filepath.Join(src, "cmake", name), []byte(text), 0o644); err != nil {
			t.Fatal(err)
		}
	}
}

func TestFetchRepoDeps(t *testing.T) {
	stem := strings.TrimSuffix(testAsset, ".zip")
	ffZip, ffSum := zipOf(t, ffmpegFiles(stem+"/"))
	giZip, giSum := zipOf(t, gameInputFiles())
	r := newFakeRepo(t, ffZip, giZip, ffZip, giZip)

	msi, err := FetchRepoDeps(context.Background(), r.src, r.work, nopProgress{})
	if err != nil {
		t.Fatal(err)
	}
	wantMSI := filepath.Join(r.src, "generated", "deps", "gameinput", testVersion, "redist", "GameInputRedist.msi")
	if msi != wantMSI {
		t.Errorf("msi = %q, want %q", msi, wantMSI)
	}
	if got, err := os.ReadFile(msi); err != nil || string(got) != "msi" {
		t.Errorf("msi content %q, %v", got, err)
	}

	ffDir := filepath.Join(r.src, "generated", "deps", "ffmpeg", stem)
	for dir, want := range map[string]string{
		ffDir: ffSum,
		filepath.Join(r.src, "generated", "deps", "gameinput", testVersion): giSum,
	} {
		// Exact bytes: lower-case hex without a newline, as the scripts write it.
		got, err := os.ReadFile(filepath.Join(dir, ".verified-sha256"))
		if err != nil || string(got) != want {
			t.Errorf("marker in %s = %q, %v; want %q", dir, got, err, want)
		}
	}
	for _, rel := range []string{"bin/avcodec-99.dll", "include/libavcodec/avcodec.h", "LICENSE"} {
		if _, err := os.Stat(filepath.Join(ffDir, filepath.FromSlash(rel))); err != nil {
			t.Error(err)
		}
	}
	// The archives are kept under their URL names for a resumed run.
	for _, name := range []string{testAsset, "microsoft.gameinput." + testVersion + ".nupkg"} {
		if _, err := os.Stat(filepath.Join(r.work.Downloads(), name)); err != nil {
			t.Error(err)
		}
	}
	r.mu.Lock()
	wantPaths := []string{"/gyan/" + testTag + "/" + testAsset,
		"/nuget/" + testVersion + "/microsoft.gameinput." + testVersion + ".nupkg"}
	if strings.Join(r.requests, " ") != strings.Join(wantPaths, " ") {
		t.Errorf("requests = %v, want %v", r.requests, wantPaths)
	}
	r.mu.Unlock()

	// With matching markers a second call makes no request.
	before := r.count()
	if _, err := FetchRepoDeps(context.Background(), r.src, r.work, nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if r.count() != before {
		t.Errorf("second call made %d requests", r.count()-before)
	}

	// A tree that lost a required file is extracted again, from the kept archive.
	if err := os.Remove(filepath.Join(ffDir, "LICENSE")); err != nil {
		t.Fatal(err)
	}
	if _, err := FetchRepoDeps(context.Background(), r.src, r.work, nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(ffDir, "LICENSE")); err != nil {
		t.Errorf("tree was not restored: %v", err)
	}
	if r.count() != before {
		t.Errorf("repair downloaded again: %d requests", r.count()-before)
	}

	// A marker for another pin is not accepted.
	if err := os.WriteFile(filepath.Join(ffDir, ".verified-sha256"), []byte(strings.Repeat("0", 64)), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := FetchRepoDeps(context.Background(), r.src, r.work, nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if !fetch.MarkerMatches(ffDir, ffSum) {
		t.Error("marker was not rewritten")
	}
}

func TestPinnedDownloadGoneIsOutdated(t *testing.T) {
	stem := strings.TrimSuffix(testAsset, ".zip")
	ffZip, _ := zipOf(t, ffmpegFiles(stem+"/"))
	giZip, _ := zipOf(t, gameInputFiles())
	r := newFakeRepo(t, ffZip, giZip, ffZip, giZip)
	delete(r.payload, "/gyan/"+testTag+"/"+testAsset)

	_, err := FetchRepoDeps(context.Background(), r.src, r.work, nopProgress{})
	if !errors.Is(err, fetch.ErrOutdated) {
		t.Fatalf("err = %v, want ErrOutdated", err)
	}
}

func TestChangedDownloadIsOutdated(t *testing.T) {
	stem := strings.TrimSuffix(testAsset, ".zip")
	ffZip, _ := zipOf(t, ffmpegFiles(stem+"/"))
	giZip, _ := zipOf(t, gameInputFiles())
	// The server sends other bytes than the pin names.
	other, _ := zipOf(t, map[string]string{"x": "y"})
	r := newFakeRepo(t, ffZip, other, ffZip, giZip)

	_, err := FetchRepoDeps(context.Background(), r.src, r.work, nopProgress{})
	if !errors.Is(err, fetch.ErrOutdated) {
		t.Fatalf("err = %v, want ErrOutdated", err)
	}
}

func TestIncompleteArchiveIsError(t *testing.T) {
	stem := strings.TrimSuffix(testAsset, ".zip")
	files := ffmpegFiles(stem + "/")
	delete(files, stem+"/LICENSE")
	ffZip, _ := zipOf(t, files)
	giZip, _ := zipOf(t, gameInputFiles())
	r := newFakeRepo(t, ffZip, giZip, ffZip, giZip)

	_, err := FetchRepoDeps(context.Background(), r.src, r.work, nopProgress{})
	if err == nil || !strings.Contains(err.Error(), "LICENSE") {
		t.Fatalf("err = %v, want a complaint about LICENSE", err)
	}
	if _, statErr := os.Stat(filepath.Join(r.src, "generated", "deps", "ffmpeg", stem)); !errors.Is(statErr, os.ErrNotExist) {
		t.Errorf("incomplete tree was left behind: %v", statErr)
	}
}

func TestMissingPinIsError(t *testing.T) {
	const goodGameInput = `set(TOX2_GAMEINPUT_VERSION "3.5.283")
set(TOX2_GAMEINPUT_SHA256 "` + "b5988cb8ff9d7009b6ddf6ad4e3ff87e91b00cc17ffcd5d628dabc21c208f100" + `")
`
	goodFFmpeg := readRepoFile(t, "cmake/ffmpeg.cmake")
	cases := []struct {
		name, ffmpeg, gameInput, want string
	}{
		{"no tag", strings.Replace(goodFFmpeg, "TOX2_FFMPEG_RELEASE_TAG", "TOX2_OTHER", 1), goodGameInput, "TOX2_FFMPEG_RELEASE_TAG"},
		{"tag with a letter", regexp.MustCompile(`(TOX2_FFMPEG_RELEASE_TAG ")[^"]*`).ReplaceAllString(goodFFmpeg, "${1}v9.1"),
			goodGameInput, "TOX2_FFMPEG_RELEASE_TAG"},
		{"asset not a zip", regexp.MustCompile(`(TOX2_FFMPEG_ASSET ")[^"]*`).ReplaceAllString(goodFFmpeg, "${1}a.tar.xz"),
			goodGameInput, "TOX2_FFMPEG_ASSET"},
		{"short hash", regexp.MustCompile(`(TOX2_FFMPEG_SHA256 ")[^"]*`).ReplaceAllString(goodFFmpeg, "${1}abcd"),
			goodGameInput, "TOX2_FFMPEG_SHA256"},
		{"dots only asset", regexp.MustCompile(`(TOX2_FFMPEG_ASSET ")[^"]*`).ReplaceAllString(goodFFmpeg, "${1}...zip"),
			goodGameInput, "not a usable file name"},
		{"no version", goodFFmpeg, strings.Replace(goodGameInput, "TOX2_GAMEINPUT_VERSION", "TOX2_X", 1), "TOX2_GAMEINPUT_VERSION"},
		{"two-part version", goodFFmpeg, strings.Replace(goodGameInput, "3.5.283", "3.5", 1), "TOX2_GAMEINPUT_VERSION"},
		{"no hash", goodFFmpeg, strings.Split(goodGameInput, "\n")[0] + "\n", "TOX2_GAMEINPUT_SHA256"},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			src := t.TempDir()
			writePins(t, src, c.ffmpeg, c.gameInput)
			work := workdir.Dir{Root: filepath.Join(t.TempDir(), "w")}
			_, err := FetchRepoDeps(context.Background(), src, work, nopProgress{})
			if err == nil || !strings.Contains(err.Error(), c.want) {
				t.Fatalf("err = %v, want it to mention %q", err, c.want)
			}
			if _, statErr := os.Stat(filepath.Join(src, "generated")); !errors.Is(statErr, os.ErrNotExist) {
				t.Errorf("a pin error must not create files: %v", statErr)
			}
		})
	}

	t.Run("no pin files", func(t *testing.T) {
		work := workdir.Dir{Root: filepath.Join(t.TempDir(), "w")}
		if _, err := FetchRepoDeps(context.Background(), t.TempDir(), work, nopProgress{}); err == nil {
			t.Fatal("want an error")
		}
	})
}
