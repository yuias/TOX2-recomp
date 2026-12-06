// Package fetch downloads the launcher's pinned files and unpacks archives.
package fetch

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"tox2-recomp/tools/launcher/internal/ui"
)

// ErrOutdated means a pinned download is gone (HTTP 404 or 410) or no longer
// matches its pin (size or SHA-256). The launcher release has to be replaced.
var ErrOutdated = errors.New("pinned download is gone or has changed")

// Pin is what a download must match. Size 0 means the size is not pinned and
// only the hash is checked (the repository pins hold a hash only).
type Pin struct {
	SHA256 string
	Size   int64
}

const (
	// maxRetries is the number of repeats after a network error or an HTTP 5xx
	// response, so a download is attempted at most maxRetries+1 times.
	maxRetries = 3
	// copyBufferSize is the read size while downloading and hashing.
	copyBufferSize = 1 << 20
)

// These are variables so tests can use a local TLS server and short delays.
var (
	httpClient = &http.Client{CheckRedirect: checkRedirect}
	// retryDelay is the wait before retry number n (1-based).
	retryDelay = func(n int) time.Duration { return time.Duration(1<<(n-1)) * time.Second }
	// stallTimeout aborts an attempt that receives no data for this long, so a
	// dead connection cannot hang the run.
	stallTimeout = 60 * time.Second
)

// errRedirectRefused marks a redirect the client will not follow. It is not
// worth repeating the request.
var errRedirectRefused = errors.New("redirect refused")

// maxRedirects matches the limit of the default client.
const maxRedirects = 10

func checkRedirect(req *http.Request, via []*http.Request) error {
	if len(via) >= maxRedirects {
		return fmt.Errorf("%w: too many redirects", errRedirectRefused)
	}
	if req.URL.Scheme != "https" {
		return fmt.Errorf("%w: redirect to %s, downloads must use HTTPS", errRedirectRefused, req.URL.Redacted())
	}
	return nil
}

// Download fetches rawURL into dest and checks it against pin. A dest that
// already matches the pin is left alone and no request is made. Otherwise the
// data goes to dest+".part", which a later call resumes with an HTTP Range
// request; the file is renamed to dest only after the size and SHA-256 match.
//
// HTTP 404 and 410 and a complete download that does not match the pin return
// an error wrapping ErrOutdated (a mismatch also deletes the .part file).
// Network errors and 5xx responses are retried. p receives the byte count of
// this one file; the caller owns the step and sums parallel downloads.
func Download(ctx context.Context, rawURL, dest string, pin Pin, p ui.Progress) error {
	u, err := url.Parse(rawURL)
	if err != nil {
		return fmt.Errorf("download: %w", err)
	}
	if u.Scheme != "https" {
		return fmt.Errorf("download %s: only HTTPS is allowed", u.Redacted())
	}
	pin.SHA256 = strings.ToLower(pin.SHA256)
	// A malformed pin is a bug in the launcher, not an outdated download.
	if b, err := hex.DecodeString(pin.SHA256); err != nil || len(b) != sha256.Size {
		return fmt.Errorf("download %s: the pinned SHA-256 %q is not 64 hex digits", u.Redacted(), pin.SHA256)
	}

	if ok, err := matches(dest, pin); err != nil {
		return fmt.Errorf("check %s: %w", dest, err)
	} else if ok {
		return nil
	}
	if err := os.MkdirAll(filepath.Dir(dest), 0o755); err != nil {
		return err
	}
	part := dest + ".part"

	for failures := 0; ; {
		resumed, err := attempt(ctx, rawURL, part, pin, p)
		if err == nil {
			ok, err := matches(part, pin)
			if err != nil {
				return fmt.Errorf("check %s: %w", part, err)
			}
			if ok {
				if err := os.Rename(part, dest); err != nil {
					return fmt.Errorf("finish download: %w", err)
				}
				return nil
			}
			os.Remove(part)
			if resumed {
				// An earlier .part may be damaged or from another version of
				// the file; one fresh download decides whether the pin is stale.
				continue
			}
			return fmt.Errorf("%s does not match its pinned size or SHA-256: %w", rawURL, ErrOutdated)
		}

		var perm *permanentError
		switch {
		case ctx.Err() != nil:
			return ctx.Err()
		case errors.As(err, &perm):
			return perm.err
		}
		failures++
		if failures > maxRetries {
			return fmt.Errorf("download %s failed after %d attempts: %w", u.Redacted(), failures, err)
		}
		select {
		case <-time.After(retryDelay(failures)):
		case <-ctx.Done():
			return ctx.Err()
		}
	}
}

// permanentError marks a failure that a repeat cannot fix.
type permanentError struct{ err error }

func (e *permanentError) Error() string { return e.err.Error() }
func (e *permanentError) Unwrap() error { return e.err }

// attempt makes one request and appends the body to part. A nil error means
// the response ended cleanly, which counts as a complete download. resumed
// reports whether it continued an existing part file.
func attempt(ctx context.Context, rawURL, part string, pin Pin, p ui.Progress) (resumed bool, err error) {
	var offset int64
	if info, err := os.Stat(part); err == nil {
		offset = info.Size()
		if pin.Size > 0 && offset > pin.Size {
			offset = 0
		}
	}
	if offset == 0 {
		os.Remove(part)
	}
	if pin.Size > 0 && offset == pin.Size {
		// The previous run ended after the last byte but before the rename.
		return true, nil
	}

	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	stall := time.AfterFunc(stallTimeout, cancel)
	defer stall.Stop()

	req, err := http.NewRequestWithContext(ctx, http.MethodGet, rawURL, nil)
	if err != nil {
		return false, &permanentError{err}
	}
	// The body must arrive as stored, or its length would not match the pin.
	req.Header.Set("Accept-Encoding", "identity")
	req.Header.Set("User-Agent", "tox2-launcher")
	if offset > 0 {
		req.Header.Set("Range", "bytes="+strconv.FormatInt(offset, 10)+"-")
	}
	resp, err := httpClient.Do(req)
	if errors.Is(err, errRedirectRefused) {
		return false, &permanentError{err}
	}
	if err != nil {
		return false, err
	}
	defer resp.Body.Close()

	switch {
	case resp.StatusCode == http.StatusNotFound || resp.StatusCode == http.StatusGone:
		return false, &permanentError{fmt.Errorf("%s is no longer available (HTTP %d): %w",
			rawURL, resp.StatusCode, ErrOutdated)}
	case resp.StatusCode >= 500:
		return false, fmt.Errorf("HTTP %d", resp.StatusCode)
	case resp.StatusCode == http.StatusRequestedRangeNotSatisfiable:
		os.Remove(part)
		return false, errors.New("HTTP 416: the partial file does not fit the server's file")
	case resp.StatusCode == http.StatusOK:
		offset = 0 // the server ignored Range and sends the whole file
	case resp.StatusCode == http.StatusPartialContent:
		var start int64
		if _, err := fmt.Sscanf(resp.Header.Get("Content-Range"), "bytes %d-", &start); err != nil || start != offset {
			os.Remove(part)
			return false, fmt.Errorf("unexpected Content-Range %q", resp.Header.Get("Content-Range"))
		}
	default:
		return false, &permanentError{fmt.Errorf("download %s: HTTP %d", rawURL, resp.StatusCode)}
	}

	total := pin.Size
	if total == 0 && resp.ContentLength >= 0 {
		total = offset + resp.ContentLength
	}
	flags := os.O_WRONLY | os.O_CREATE
	if offset == 0 {
		flags |= os.O_TRUNC
	} else {
		flags |= os.O_APPEND
	}
	f, err := os.OpenFile(part, flags, 0o644)
	if err != nil {
		return false, &permanentError{err}
	}
	w := &partWriter{f: f, done: offset, total: total, p: p, stall: stall}
	// A server that sends more than the pin allows is stopped one byte past it;
	// the size check then reports the mismatch.
	var body io.Reader = resp.Body
	if pin.Size > 0 {
		body = io.LimitReader(body, pin.Size-offset+1)
	}
	_, err = io.CopyBuffer(w, struct{ io.Reader }{body}, make([]byte, copyBufferSize))
	closeErr := f.Close()
	if w.err != nil {
		return false, &permanentError{w.err}
	}
	if err == nil {
		err = closeErr
	}
	return offset > 0, err
}

// partWriter appends to the part file and reports progress. A failed write is
// kept apart from read errors, because only the latter are worth a retry.
type partWriter struct {
	f           *os.File
	done, total int64
	p           ui.Progress
	stall       *time.Timer
	err         error
}

func (w *partWriter) Write(b []byte) (int, error) {
	w.stall.Reset(stallTimeout)
	n, err := w.f.Write(b)
	if err != nil {
		w.err = err
		return n, err
	}
	w.done += int64(n)
	w.p.Bytes(w.done, w.total)
	return n, nil
}

// matches reports whether path exists with the pinned size and SHA-256. A
// missing file is not an error.
func matches(path string, pin Pin) (bool, error) {
	f, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return false, err
	}
	if info.IsDir() || (pin.Size > 0 && info.Size() != pin.Size) {
		return false, nil
	}
	h := sha256.New()
	if _, err := io.CopyBuffer(h, struct{ io.Reader }{f}, make([]byte, copyBufferSize)); err != nil {
		return false, err
	}
	return hex.EncodeToString(h.Sum(nil)) == pin.SHA256, nil
}
