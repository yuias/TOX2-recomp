package fetch

import (
	"archive/tar"
	"archive/zip"
	"bytes"
	"compress/gzip"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/klauspost/compress/zstd"
)

// nopProgress discards progress reports and remembers the last byte count.
type nopProgress struct{ lastDone, lastTotal atomic.Int64 }

func (p *nopProgress) Step(string)    {}
func (p *nopProgress) Warn(string)    {}
func (p *nopProgress) Done()          {}
func (p *nopProgress) Count(int, int) {}
func (p *nopProgress) Bytes(done, total int64) {
	p.lastDone.Store(done)
	p.lastTotal.Store(total)
}

func randomBytes(t *testing.T, n int) []byte {
	t.Helper()
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		t.Fatal(err)
	}
	return b
}

func pinOf(data []byte) Pin {
	sum := sha256.Sum256(data)
	return Pin{SHA256: hex.EncodeToString(sum[:]), Size: int64(len(data))}
}

// useServer points the package at a local TLS server with no retry delay.
func useServer(t *testing.T, h http.Handler) *httptest.Server {
	t.Helper()
	srv := httptest.NewTLSServer(h)
	oldClient, oldDelay := httpClient, retryDelay
	client := srv.Client()
	// The production redirect policy applies to the test client too.
	client.CheckRedirect = oldClient.CheckRedirect
	httpClient = client
	retryDelay = func(int) time.Duration { return time.Millisecond }
	t.Cleanup(func() {
		srv.Close()
		httpClient, retryDelay = oldClient, oldDelay
	})
	return srv
}

func TestResumeAfterTruncation(t *testing.T) {
	data := randomBytes(t, 1<<20)
	var requests atomic.Int32
	var secondRange atomic.Value
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if requests.Add(1) == 1 {
			w.Header().Set("Content-Length", "1048576")
			w.Write(data[:300_000])
			w.(http.Flusher).Flush()
			panic(http.ErrAbortHandler) // closes the connection mid-body
		}
		secondRange.Store(r.Header.Get("Range"))
		http.ServeContent(w, r, "f", time.Time{}, bytes.NewReader(data))
	}))

	dest := filepath.Join(t.TempDir(), "f.bin")
	p := &nopProgress{}
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), p); err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(dest)
	if err != nil || !bytes.Equal(got, data) {
		t.Fatalf("downloaded file differs from the source (err %v)", err)
	}
	if n := requests.Load(); n != 2 {
		t.Errorf("requests = %d, want 2", n)
	}
	rng, _ := secondRange.Load().(string)
	if !strings.HasPrefix(rng, "bytes=") || rng == "bytes=0-" || !strings.HasSuffix(rng, "-") {
		t.Errorf("second request Range = %q, want a resume offset", rng)
	}
	if _, err := os.Stat(dest + ".part"); !errors.Is(err, os.ErrNotExist) {
		t.Errorf(".part still exists: %v", err)
	}
	if p.lastDone.Load() != int64(len(data)) || p.lastTotal.Load() != int64(len(data)) {
		t.Errorf("last progress = %d/%d, want %d/%d", p.lastDone.Load(), p.lastTotal.Load(), len(data), len(data))
	}
}

func TestResumeFromExistingPart(t *testing.T) {
	data := randomBytes(t, 200_000)
	var gotRange atomic.Value
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		gotRange.Store(r.Header.Get("Range"))
		http.ServeContent(w, r, "f", time.Time{}, bytes.NewReader(data))
	}))
	dest := filepath.Join(t.TempDir(), "f.bin")
	if err := os.WriteFile(dest+".part", data[:50_000], 0o644); err != nil {
		t.Fatal(err)
	}
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if rng, _ := gotRange.Load().(string); rng != "bytes=50000-" {
		t.Errorf("Range = %q, want bytes=50000-", rng)
	}
	if got, _ := os.ReadFile(dest); !bytes.Equal(got, data) {
		t.Error("downloaded file differs from the source")
	}
}

func TestServerIgnoringRangeRestarts(t *testing.T) {
	data := randomBytes(t, 100_000)
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Write(data) // always 200, never 206
	}))
	dest := filepath.Join(t.TempDir(), "f.bin")
	if err := os.WriteFile(dest+".part", data[:30_000], 0o644); err != nil {
		t.Fatal(err)
	}
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(dest); !bytes.Equal(got, data) {
		t.Error("downloaded file differs from the source")
	}
}

func TestServerErrorIsRetried(t *testing.T) {
	data := randomBytes(t, 10_000)
	var requests atomic.Int32
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if requests.Add(1) <= 2 {
			http.Error(w, "busy", http.StatusServiceUnavailable)
			return
		}
		w.Write(data)
	}))
	dest := filepath.Join(t.TempDir(), "f.bin")
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if n := requests.Load(); n != 3 {
		t.Errorf("requests = %d, want 3", n)
	}
}

func TestServerErrorGivesUp(t *testing.T) {
	var requests atomic.Int32
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		requests.Add(1)
		http.Error(w, "busy", http.StatusBadGateway)
	}))
	dest := filepath.Join(t.TempDir(), "f.bin")
	err := Download(context.Background(), srv.URL+"/f.bin", dest, Pin{SHA256: strings.Repeat("0", 64)}, &nopProgress{})
	if err == nil || errors.Is(err, ErrOutdated) {
		t.Fatalf("err = %v, want a plain failure", err)
	}
	if n := requests.Load(); n != maxRetries+1 {
		t.Errorf("requests = %d, want %d", n, maxRetries+1)
	}
}

func TestHashMismatchIsOutdated(t *testing.T) {
	data := randomBytes(t, 50_000)
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.Write(data) }))
	dest := filepath.Join(t.TempDir(), "f.bin")
	pin := pinOf(data)
	pin.SHA256 = strings.Repeat("a", 64)
	err := Download(context.Background(), srv.URL+"/f.bin", dest, pin, &nopProgress{})
	if !errors.Is(err, ErrOutdated) {
		t.Fatalf("err = %v, want ErrOutdated", err)
	}
	if !strings.Contains(err.Error(), srv.URL) {
		t.Errorf("error does not name the URL: %v", err)
	}
	for _, name := range []string{dest, dest + ".part"} {
		if _, err := os.Stat(name); !errors.Is(err, os.ErrNotExist) {
			t.Errorf("%s exists after a mismatch: %v", name, err)
		}
	}
}

func TestSizeMismatchIsOutdated(t *testing.T) {
	data := randomBytes(t, 50_000)
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.Write(data) }))
	dest := filepath.Join(t.TempDir(), "f.bin")
	pin := pinOf(data)
	pin.Size++
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pin, &nopProgress{}); !errors.Is(err, ErrOutdated) {
		t.Fatalf("err = %v, want ErrOutdated", err)
	}
	// With Size 0 the hash alone decides.
	pin.Size = 0
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pin, &nopProgress{}); err != nil {
		t.Fatalf("hash-only pin: %v", err)
	}
}

func TestDamagedPartIsRetriedFresh(t *testing.T) {
	data := randomBytes(t, 60_000)
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		http.ServeContent(w, r, "f", time.Time{}, bytes.NewReader(data))
	}))
	dest := filepath.Join(t.TempDir(), "f.bin")
	if err := os.WriteFile(dest+".part", randomBytes(t, 20_000), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatalf("a damaged .part must not make the pin look stale: %v", err)
	}
	if got, _ := os.ReadFile(dest); !bytes.Equal(got, data) {
		t.Error("downloaded file differs from the source")
	}
}

func TestNotFoundIsOutdated(t *testing.T) {
	for _, code := range []int{http.StatusNotFound, http.StatusGone} {
		var requests atomic.Int32
		srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			requests.Add(1)
			http.Error(w, "gone", code)
		}))
		dest := filepath.Join(t.TempDir(), "f.bin")
		err := Download(context.Background(), srv.URL+"/f.bin", dest, Pin{SHA256: strings.Repeat("0", 64)}, &nopProgress{})
		if !errors.Is(err, ErrOutdated) {
			t.Errorf("HTTP %d: err = %v, want ErrOutdated", code, err)
		}
		if n := requests.Load(); n != 1 {
			t.Errorf("HTTP %d: requests = %d, want 1", code, n)
		}
	}
}

func TestCompleteFileNotRedownloaded(t *testing.T) {
	data := randomBytes(t, 20_000)
	var requests atomic.Int32
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		requests.Add(1)
		w.Write(data)
	}))
	dest := filepath.Join(t.TempDir(), "f.bin")
	if err := os.WriteFile(dest, data, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if n := requests.Load(); n != 0 {
		t.Errorf("requests = %d, want 0", n)
	}

	// A wrong file at dest is replaced.
	if err := os.WriteFile(dest, []byte("stale"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(dest); !bytes.Equal(got, data) {
		t.Error("stale file was not replaced")
	}
}

func TestPlainHTTPRefused(t *testing.T) {
	err := Download(context.Background(), "http://example.invalid/f.bin", filepath.Join(t.TempDir(), "f"),
		Pin{SHA256: strings.Repeat("0", 64)}, &nopProgress{})
	if err == nil || !strings.Contains(err.Error(), "HTTPS") {
		t.Errorf("err = %v, want an HTTPS refusal", err)
	}
}

func TestRedirectToPlainHTTPRefused(t *testing.T) {
	var requests atomic.Int32
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		requests.Add(1)
		http.Redirect(w, r, "http://example.invalid/f.bin", http.StatusFound)
	}))
	err := Download(context.Background(), srv.URL+"/f.bin", filepath.Join(t.TempDir(), "f"),
		Pin{SHA256: strings.Repeat("0", 64)}, &nopProgress{})
	if err == nil || !strings.Contains(err.Error(), "HTTPS") {
		t.Errorf("err = %v, want an HTTPS refusal", err)
	}
	if n := requests.Load(); n != 1 {
		t.Errorf("requests = %d, want 1 (a refused redirect is not retried)", n)
	}
}

func TestDownloadCancelled(t *testing.T) {
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		<-r.Context().Done()
	}))
	ctx, cancel := context.WithTimeout(context.Background(), 100*time.Millisecond)
	defer cancel()
	err := Download(ctx, srv.URL+"/f.bin", filepath.Join(t.TempDir(), "f"), Pin{SHA256: strings.Repeat("0", 64)}, &nopProgress{})
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Errorf("err = %v, want context.DeadlineExceeded", err)
	}
}

func TestLongDestinationPath(t *testing.T) {
	long := t.TempDir()
	for len(long) < 300 {
		long = filepath.Join(long, strings.Repeat("d", 40))
	}

	data := randomBytes(t, 10_000)
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.Write(data) }))
	dest := filepath.Join(long, "download.bin")
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatalf("download to a %d-character path: %v", len(dest), err)
	}

	archive := filepath.Join(t.TempDir(), "a.zip")
	writeZip(t, archive, map[string]string{"top/sub/file.txt": "hello"})
	out := filepath.Join(long, "out")
	if err := Extract(archive, out, "zip", "top"); err != nil {
		t.Fatalf("extract to a %d-character path: %v", len(out), err)
	}
	if got, err := os.ReadFile(filepath.Join(out, "sub", "file.txt")); err != nil || string(got) != "hello" {
		t.Errorf("extracted file = %q, %v", got, err)
	}
}

func TestNonASCIIDestination(t *testing.T) {
	base := filepath.Join(t.TempDir(), "テイルズ 作業")
	data := randomBytes(t, 10_000)
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.Write(data) }))
	dest := filepath.Join(base, "ダウンロード.bin")
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatal(err)
	}

	archive := filepath.Join(base, "アーカイブ.zip")
	writeZip(t, archive, map[string]string{"フォルダ/ファイル.txt": "こんにちは"})
	out := filepath.Join(base, "展開先")
	if err := Extract(archive, out, "zip", ""); err != nil {
		t.Fatal(err)
	}
	if got, err := os.ReadFile(filepath.Join(out, "フォルダ", "ファイル.txt")); err != nil || string(got) != "こんにちは" {
		t.Errorf("extracted file = %q, %v", got, err)
	}
}

// Archive builders. Entries are written in sorted order only where a test needs it.

func writeZip(t *testing.T, path string, files map[string]string) {
	t.Helper()
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)
	for name, body := range files {
		w, err := zw.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		w.Write([]byte(body))
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, buf.Bytes(), 0o644); err != nil {
		t.Fatal(err)
	}
}

type tarEntry struct {
	name, body, link string
	typ              byte
}

func tarBytes(t *testing.T, entries []tarEntry) []byte {
	t.Helper()
	var buf bytes.Buffer
	tw := tar.NewWriter(&buf)
	for _, e := range entries {
		hdr := &tar.Header{Name: e.name, Typeflag: e.typ, Mode: 0o644, Linkname: e.link}
		switch e.typ {
		case 0:
			hdr.Typeflag = tar.TypeReg
			fallthrough
		case tar.TypeReg:
			hdr.Size = int64(len(e.body))
		case tar.TypeDir:
			hdr.Mode = 0o755
		}
		if err := tw.WriteHeader(hdr); err != nil {
			t.Fatal(err)
		}
		if hdr.Size > 0 {
			tw.Write([]byte(e.body))
		}
	}
	if err := tw.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func writeTarZst(t *testing.T, path string, entries []tarEntry) {
	t.Helper()
	var buf bytes.Buffer
	xw, err := zstd.NewWriter(&buf)
	if err != nil {
		t.Fatal(err)
	}
	xw.Write(tarBytes(t, entries))
	if err := xw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, buf.Bytes(), 0o644); err != nil {
		t.Fatal(err)
	}
}

func writeTarGz(t *testing.T, path string, entries []tarEntry) {
	t.Helper()
	var buf bytes.Buffer
	gw := gzip.NewWriter(&buf)
	gw.Write(tarBytes(t, entries))
	if err := gw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, buf.Bytes(), 0o644); err != nil {
		t.Fatal(err)
	}
}

func TestExtractTarZst(t *testing.T) {
	dir := t.TempDir()
	archive := filepath.Join(dir, "a.tar.zst")
	big := string(randomBytes(t, 300_000))
	writeTarZst(t, archive, []tarEntry{
		{name: "top/", typ: tar.TypeDir},
		{name: "top/bin/", typ: tar.TypeDir},
		{name: "top/bin/tool.exe", body: "binary"},
		{name: "top/big.bin", body: big},
		{name: "top/empty-dir/", typ: tar.TypeDir},
	})
	out := filepath.Join(dir, "out")
	if err := Extract(archive, out, "tar.zst", "top"); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(filepath.Join(out, "bin", "tool.exe")); string(got) != "binary" {
		t.Errorf("tool.exe = %q", got)
	}
	if got, _ := os.ReadFile(filepath.Join(out, "big.bin")); string(got) != big {
		t.Error("big.bin differs")
	}
	if info, err := os.Stat(filepath.Join(out, "empty-dir")); err != nil || !info.IsDir() {
		t.Errorf("empty-dir: %v", err)
	}
	assertNoStaging(t, out)
}

func TestExtractTarGzAndZip(t *testing.T) {
	dir := t.TempDir()
	gz := filepath.Join(dir, "a.tar.gz")
	writeTarGz(t, gz, []tarEntry{{name: "./x/one.txt", body: "1"}, {name: "x/two.txt", body: "2"}})
	out := filepath.Join(dir, "gz")
	if err := Extract(gz, out, "tar.gz", ""); err != nil {
		t.Fatal(err)
	}
	for name, want := range map[string]string{"x/one.txt": "1", "x/two.txt": "2"} {
		if got, _ := os.ReadFile(filepath.Join(out, filepath.FromSlash(name))); string(got) != want {
			t.Errorf("%s = %q, want %q", name, got, want)
		}
	}

	zp := filepath.Join(dir, "a.zip")
	writeZip(t, zp, map[string]string{"a.txt": "A", "d/b.txt": "B"})
	out = filepath.Join(dir, "zip")
	if err := Extract(zp, out, "zip", ""); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(filepath.Join(out, "d", "b.txt")); string(got) != "B" {
		t.Errorf("d/b.txt = %q", got)
	}
}

func TestExtractReplacesExistingDestination(t *testing.T) {
	dir := t.TempDir()
	zp := filepath.Join(dir, "a.zip")
	writeZip(t, zp, map[string]string{"new.txt": "new"})
	out := filepath.Join(dir, "out")
	if err := os.MkdirAll(out, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(out, "old.txt"), []byte("old"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := Extract(zp, out, "zip", ""); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(out, "old.txt")); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("old.txt survived the replacement: %v", err)
	}
	if got, _ := os.ReadFile(filepath.Join(out, "new.txt")); string(got) != "new" {
		t.Errorf("new.txt = %q", got)
	}
}

func TestStripPrefix(t *testing.T) {
	dir := t.TempDir()
	zp := filepath.Join(dir, "a.zip")
	writeZip(t, zp, map[string]string{"pkg-1.0/bin/a.txt": "a", "pkg-1.0/b.txt": "b"})
	out := filepath.Join(dir, "out")
	if err := Extract(zp, out, "zip", "pkg-1.0"); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(filepath.Join(out, "bin", "a.txt")); string(got) != "a" {
		t.Errorf("bin/a.txt = %q", got)
	}
	if _, err := os.Stat(filepath.Join(out, "pkg-1.0")); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("the strip directory was kept: %v", err)
	}

	// An entry outside the strip directory means the archive is not the pinned one.
	other := filepath.Join(dir, "other.zip")
	writeZip(t, other, map[string]string{"pkg-1.0/a.txt": "a", "stray.txt": "x"})
	out2 := filepath.Join(dir, "out2")
	if err := Extract(other, out2, "zip", "pkg-1.0"); err == nil {
		t.Error("an entry outside the strip directory was accepted")
	}
	if _, err := os.Stat(out2); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("destination exists after a failed extract: %v", err)
	}
}

func TestRejectTraversalEntry(t *testing.T) {
	names := []string{
		"../evil.txt",
		"a/../../evil.txt",
		`..\evil.txt`,
		"/abs/evil.txt",
		`\abs\evil.txt`,
		"C:/evil.txt",
		`C:\evil.txt`,
		"c:evil.txt",
		"file.txt:stream",
	}
	for _, name := range names {
		dir := t.TempDir()
		out := filepath.Join(dir, "out")

		zp := filepath.Join(dir, "a.zip")
		writeZip(t, zp, map[string]string{"ok.txt": "ok", name: "evil"})
		if err := Extract(zp, out, "zip", ""); err == nil {
			t.Errorf("zip entry %q was accepted", name)
		}

		tp := filepath.Join(dir, "a.tar.gz")
		writeTarGz(t, tp, []tarEntry{{name: "ok.txt", body: "ok"}, {name: name, body: "evil"}})
		if err := Extract(tp, out, "tar.gz", ""); err == nil {
			t.Errorf("tar entry %q was accepted", name)
		}

		if _, err := os.Stat(out); !errors.Is(err, os.ErrNotExist) {
			t.Errorf("%q: destination exists after a rejected archive: %v", name, err)
		}
		if _, err := os.Stat(filepath.Join(dir, "evil.txt")); err == nil {
			t.Errorf("%q: a file was written outside the destination", name)
		}
		entries, _ := os.ReadDir(dir)
		for _, e := range entries {
			if strings.Contains(e.Name(), ".staging-") {
				t.Errorf("%q: staging directory %s left behind", name, e.Name())
			}
		}
	}
}

func TestRejectEscapingSymlink(t *testing.T) {
	for _, link := range []string{"../../../outside", "/etc/passwd", `C:\Windows`, "x/../../../../outside"} {
		dir := t.TempDir()
		tp := filepath.Join(dir, "a.tar.gz")
		writeTarGz(t, tp, []tarEntry{{name: "a/b/link", typ: tar.TypeSymlink, link: link}})
		out := filepath.Join(dir, "out")
		if err := Extract(tp, out, "tar.gz", ""); err == nil {
			t.Errorf("symlink to %q was accepted", link)
		}
		if _, err := os.Lstat(out); !errors.Is(err, os.ErrNotExist) {
			t.Errorf("%q: destination exists after a rejected archive: %v", link, err)
		}
	}
}

func TestHardLinkCopiesEarlierEntry(t *testing.T) {
	dir := t.TempDir()
	tp := filepath.Join(dir, "a.tar.gz")
	writeTarGz(t, tp, []tarEntry{
		{name: "top/a.txt", body: "shared"},
		{name: "top/b.txt", typ: tar.TypeLink, link: "top/a.txt"},
	})
	out := filepath.Join(dir, "out")
	if err := Extract(tp, out, "tar.gz", "top"); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(filepath.Join(out, "b.txt")); string(got) != "shared" {
		t.Errorf("b.txt = %q", got)
	}
}

func TestUnsupportedFormat(t *testing.T) {
	dir := t.TempDir()
	if err := Extract(filepath.Join(dir, "a"), filepath.Join(dir, "out"), "rar", ""); err == nil {
		t.Error("an unknown format was accepted")
	}
}

func assertNoStaging(t *testing.T, out string) {
	t.Helper()
	entries, err := os.ReadDir(filepath.Dir(out))
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range entries {
		if strings.Contains(e.Name(), ".staging-") {
			t.Errorf("staging directory %s left behind", e.Name())
		}
	}
}

func TestMarkerFormat(t *testing.T) {
	const sum = "158471fd3b5c4f0a8e2d9b7c6a1f0e3d4c5b6a79880a1b2c3d4e5f60718293a4"
	dir := filepath.Join(t.TempDir(), "deps", "ffmpeg", "stem")
	// Mixed case in, lower case out, as the fetch scripts store it.
	if err := WriteMarker(dir, strings.ToUpper(sum)); err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(filepath.Join(dir, ".verified-sha256"))
	if err != nil {
		t.Fatal(err)
	}
	// Literal bytes of Set-Content -NoNewline: the hash alone, no line ending.
	if string(got) != "158471fd3b5c4f0a8e2d9b7c6a1f0e3d4c5b6a79880a1b2c3d4e5f60718293a4" {
		t.Errorf("marker = %q", got)
	}
	if !MarkerMatches(dir, sum) || !MarkerMatches(dir, strings.ToUpper(sum)) {
		t.Error("MarkerMatches rejects the value that was written")
	}
	if MarkerMatches(dir, strings.Repeat("0", 64)) || MarkerMatches(dir, "") {
		t.Error("MarkerMatches accepts a different value")
	}
	if MarkerMatches(t.TempDir(), sum) {
		t.Error("MarkerMatches accepts a directory without a marker")
	}

	// The CMake modules and the scripts tolerate surrounding whitespace.
	if err := os.WriteFile(filepath.Join(dir, ".verified-sha256"), []byte(" "+sum+"\r\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if !MarkerMatches(dir, sum) {
		t.Error("MarkerMatches is not whitespace tolerant")
	}
	if err := WriteMarker(dir, "not-a-hash"); err == nil {
		t.Error("WriteMarker accepted a value that is not a SHA-256")
	}
}

func TestStalledConnectionIsRetried(t *testing.T) {
	data := randomBytes(t, 100_000)
	var requests atomic.Int32
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if requests.Add(1) == 1 {
			w.Header().Set("Content-Length", "100000")
			w.Write(data[:1000])
			w.(http.Flusher).Flush()
			<-r.Context().Done() // sends nothing more until the client gives up
			return
		}
		http.ServeContent(w, r, "f", time.Time{}, bytes.NewReader(data))
	}))
	old := stallTimeout
	stallTimeout = 200 * time.Millisecond
	t.Cleanup(func() { stallTimeout = old })

	dest := filepath.Join(t.TempDir(), "f.bin")
	if err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{}); err != nil {
		t.Fatal(err)
	}
	if n := requests.Load(); n != 2 {
		t.Errorf("requests = %d, want 2", n)
	}
}

func TestRedirectLoopIsStopped(t *testing.T) {
	var requests atomic.Int32
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		requests.Add(1)
		http.Redirect(w, r, r.URL.Path, http.StatusFound)
	}))
	err := Download(context.Background(), srv.URL+"/f.bin", filepath.Join(t.TempDir(), "f"),
		Pin{SHA256: strings.Repeat("0", 64)}, &nopProgress{})
	if err == nil || !strings.Contains(err.Error(), "too many redirects") {
		t.Fatalf("err = %v, want too many redirects", err)
	}
	if n := requests.Load(); n != maxRedirects {
		t.Errorf("requests = %d, want %d (no retry)", n, maxRedirects)
	}
}

func TestMalformedPinIsNotOutdated(t *testing.T) {
	var requests atomic.Int32
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { requests.Add(1) }))
	for _, sum := range []string{"", "abc", strings.Repeat("g", 64), strings.Repeat("a", 63)} {
		err := Download(context.Background(), srv.URL+"/f.bin", filepath.Join(t.TempDir(), "f"),
			Pin{SHA256: sum}, &nopProgress{})
		if err == nil || errors.Is(err, ErrOutdated) {
			t.Errorf("pin %q: err = %v, want a plain error", sum, err)
		}
	}
	if n := requests.Load(); n != 0 {
		t.Errorf("requests = %d, want 0", n)
	}
}

func TestOversizedBodyIsStopped(t *testing.T) {
	data := randomBytes(t, 50_000)
	var sent atomic.Int64
	srv := useServer(t, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		// 64 MiB, far more than the pin allows.
		chunk := make([]byte, 1<<20)
		for i := 0; i < 64; i++ {
			n, err := w.Write(chunk)
			sent.Add(int64(n))
			if err != nil {
				return
			}
		}
	}))
	dest := filepath.Join(t.TempDir(), "f.bin")
	err := Download(context.Background(), srv.URL+"/f.bin", dest, pinOf(data), &nopProgress{})
	if !errors.Is(err, ErrOutdated) {
		t.Fatalf("err = %v, want ErrOutdated", err)
	}
	if _, err := os.Stat(dest + ".part"); !errors.Is(err, os.ErrNotExist) {
		t.Errorf(".part still exists: %v", err)
	}
}

// requireSymlinks skips the test where the process may not create symlinks
// (Windows without Developer Mode or the privilege).
func requireSymlinks(t *testing.T) {
	t.Helper()
	dir := t.TempDir()
	if err := os.Symlink("target", filepath.Join(dir, "probe")); err != nil {
		t.Skipf("cannot create symlinks here: %v", err)
	}
}

func TestSymlinkChainCannotEscape(t *testing.T) {
	requireSymlinks(t)
	// d/l1 resolves to the root, so d/l1/l2 is a link in the root and its ".."
	// leaves it. Each link looks harmless when only its name is checked.
	chain := []tarEntry{
		{name: "d/", typ: tar.TypeDir},
		{name: "d/l1", typ: tar.TypeSymlink, link: ".."},
		{name: "d/l1/l2", typ: tar.TypeSymlink, link: ".."},
	}
	t.Run("file", func(t *testing.T) {
		base := t.TempDir()
		tp := filepath.Join(base, "a.tar.gz")
		writeTarGz(t, tp, append(chain, tarEntry{name: "d/l1/l2/evil.txt", body: "evil"}))
		out := filepath.Join(base, "sub", "out")
		if err := Extract(tp, out, "tar.gz", ""); err == nil {
			t.Error("a write through a symlink chain was accepted")
		}
		if _, err := os.Stat(filepath.Join(base, "sub", "evil.txt")); err == nil {
			t.Error("evil.txt was written outside the destination")
		}
		if _, err := os.Stat(out); !errors.Is(err, os.ErrNotExist) {
			t.Errorf("destination exists after a rejected archive: %v", err)
		}
	})
	t.Run("hard link source", func(t *testing.T) {
		base := t.TempDir()
		if err := os.MkdirAll(filepath.Join(base, "sub"), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(base, "sub", "secret.txt"), []byte("secret"), 0o644); err != nil {
			t.Fatal(err)
		}
		tp := filepath.Join(base, "a.tar.gz")
		writeTarGz(t, tp, append(chain, tarEntry{name: "copy.txt", typ: tar.TypeLink, link: "d/l1/l2/secret.txt"}))
		out := filepath.Join(base, "sub", "out")
		if err := Extract(tp, out, "tar.gz", ""); err == nil {
			t.Error("a hard link source outside the destination was accepted")
		}
		if _, err := os.Stat(filepath.Join(out, "copy.txt")); err == nil {
			t.Error("the outside file was copied into the destination")
		}
	})
}

func TestSymlinkInsideDestinationIsExtracted(t *testing.T) {
	requireSymlinks(t)
	base := t.TempDir()
	tp := filepath.Join(base, "a.tar.gz")
	writeTarGz(t, tp, []tarEntry{
		{name: "real.txt", body: "data"},
		{name: "sub/link", typ: tar.TypeSymlink, link: "../real.txt"},
	})
	out := filepath.Join(base, "out")
	if err := Extract(tp, out, "tar.gz", ""); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(filepath.Join(out, "sub", "link")); string(got) != "data" {
		t.Errorf("sub/link = %q", got)
	}
}

func TestExtractRestoresOldDestinationOnFailure(t *testing.T) {
	dir := t.TempDir()
	out := filepath.Join(dir, "out")
	if err := os.MkdirAll(out, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(out, "old.txt"), []byte("old"), 0o644); err != nil {
		t.Fatal(err)
	}
	zp := filepath.Join(dir, "bad.zip")
	writeZip(t, zp, map[string]string{"../evil.txt": "x"})
	if err := Extract(zp, out, "zip", ""); err == nil {
		t.Fatal("a bad archive was accepted")
	}
	if got, _ := os.ReadFile(filepath.Join(out, "old.txt")); string(got) != "old" {
		t.Errorf("the previous destination was not kept: %q", got)
	}
}
