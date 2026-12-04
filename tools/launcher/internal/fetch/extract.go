package fetch

import (
	"archive/tar"
	"archive/zip"
	"compress/gzip"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"strings"

	"github.com/klauspost/compress/zstd"
)

// Extract unpacks a zip, tar.gz or tar.zst archive into destDir. Entries are
// first written to destDir+".staging-<pid>" and that directory is renamed to
// destDir at the end, so destDir never holds a half-extracted tree. An existing
// destDir is replaced, and restored if the replacement fails.
//
// strip names a top-level directory that every entry must lie under; it is
// removed from the entry names. An entry outside it is an error. Entries with
// absolute names, ".." elements, a drive letter or colon are rejected, as are
// symlinks whose target leaves destDir. Every write goes through an os.Root
// on the staging directory, which also stops a chain of symlinks that each look
// harmless from leading a later entry out of it.
func Extract(archive, destDir, format, strip string) (err error) {
	destDir, err = filepath.Abs(destDir)
	if err != nil {
		return err
	}
	staging := fmt.Sprintf("%s.staging-%d", destDir, os.Getpid())
	if err := os.RemoveAll(staging); err != nil {
		return err
	}
	if err := os.MkdirAll(staging, 0o755); err != nil {
		return err
	}
	defer func() {
		if err != nil {
			os.RemoveAll(staging)
		}
	}()

	root, err := os.OpenRoot(staging)
	if err != nil {
		return err
	}
	defer root.Close()
	s := &sink{root: root}
	if s.strip, err = cleanName(strip); err != nil {
		return fmt.Errorf("strip prefix: %w", err)
	}
	switch format {
	case "zip":
		err = extractZip(archive, s)
	case "tar.gz":
		err = extractTarGz(archive, s)
	case "tar.zst":
		err = extractTarZst(archive, s)
	default:
		err = fmt.Errorf("unsupported archive format %q", format)
	}
	if err != nil {
		return fmt.Errorf("extract %s: %w", filepath.Base(archive), err)
	}
	// Windows cannot rename a directory that has an open handle.
	if err := root.Close(); err != nil {
		return err
	}

	old := fmt.Sprintf("%s.old-%d", destDir, os.Getpid())
	if err := os.RemoveAll(old); err != nil {
		return err
	}
	hadOld := true
	if err := os.Rename(destDir, old); errors.Is(err, fs.ErrNotExist) {
		hadOld = false
	} else if err != nil {
		return err
	}
	if err := os.Rename(staging, destDir); err != nil {
		if hadOld {
			os.Rename(old, destDir)
		}
		return err
	}
	return os.RemoveAll(old)
}

func extractZip(archive string, s *sink) error {
	zr, err := zip.OpenReader(archive)
	if err != nil {
		return err
	}
	defer zr.Close()
	for _, zf := range zr.File {
		mode := zf.Mode()
		var kind entryKind
		switch {
		case mode&fs.ModeSymlink != 0:
			kind = kindSymlink
		case zf.FileInfo().IsDir():
			kind = kindDir
		case mode.IsRegular():
			kind = kindFile
		default:
			return fmt.Errorf("entry %q has an unsupported type", zf.Name)
		}
		rc, err := zf.Open()
		if err != nil {
			return err
		}
		err = s.add(zf.Name, kind, mode, rc)
		rc.Close()
		if err != nil {
			return err
		}
	}
	return nil
}

func extractTarGz(archive string, s *sink) error {
	f, err := os.Open(archive)
	if err != nil {
		return err
	}
	defer f.Close()
	gz, err := gzip.NewReader(f)
	if err != nil {
		return err
	}
	defer gz.Close()
	return extractTar(gz, s)
}

// zstdMaxWindow is the largest back-reference window the decoder accepts. The
// LLVM release is compressed with a 1 GiB window (zstd --long=30), and the
// decoder default is smaller. The window is also the decoder's memory use, so
// the limit is kept at what the pinned archives need.
const zstdMaxWindow = 1 << 30

func extractTarZst(archive string, s *sink) error {
	f, err := os.Open(archive)
	if err != nil {
		return err
	}
	defer f.Close()
	zr, err := zstd.NewReader(f, zstd.WithDecoderMaxWindow(zstdMaxWindow))
	if err != nil {
		return err
	}
	defer zr.Close()
	return extractTar(zr, s)
}

func extractTar(r io.Reader, s *sink) error {
	tr := tar.NewReader(r)
	for {
		hdr, err := tr.Next()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
		mode := hdr.FileInfo().Mode()
		switch hdr.Typeflag {
		case tar.TypeXGlobalHeader:
			continue
		case tar.TypeDir:
			err = s.add(hdr.Name, kindDir, mode, nil)
		case tar.TypeReg:
			err = s.add(hdr.Name, kindFile, mode, tr)
		case tar.TypeSymlink:
			err = s.add(hdr.Name, kindSymlink, mode, strings.NewReader(hdr.Linkname))
		case tar.TypeLink:
			err = s.add(hdr.Name, kindHardlink, mode, strings.NewReader(hdr.Linkname))
		default:
			err = fmt.Errorf("entry %q has an unsupported type %q", hdr.Name, hdr.Typeflag)
		}
		if err != nil {
			return err
		}
	}
}

type entryKind int

const (
	kindDir entryKind = iota
	kindFile
	kindSymlink
	kindHardlink
)

// sink writes archive entries below root after checking their names. All file
// operations go through root, which refuses any path that leaves the directory,
// including through symlinks created by earlier entries.
type sink struct {
	root  *os.Root
	strip string // cleaned, slash-separated; empty for none
}

// add writes one entry. For a symlink or hard link, data holds the link target.
func (s *sink) add(name string, kind entryKind, mode fs.FileMode, data io.Reader) error {
	rel, skip, err := s.relPath(name)
	if err != nil || skip {
		return err
	}
	local := filepath.FromSlash(rel)
	if kind == kindDir {
		return s.root.MkdirAll(local, 0o755)
	}
	if err := s.root.MkdirAll(filepath.Dir(local), 0o755); err != nil {
		return err
	}

	switch kind {
	case kindSymlink:
		b, err := io.ReadAll(io.LimitReader(data, 4096))
		if err != nil {
			return err
		}
		target := strings.ReplaceAll(string(b), `\`, "/")
		if strings.ContainsAny(target, ":\x00") || strings.HasPrefix(target, "/") {
			return fmt.Errorf("symlink %q points to %q, which is not a relative path", name, target)
		}
		if resolved := path.Join(path.Dir(rel), target); resolved == ".." || strings.HasPrefix(resolved, "../") {
			return fmt.Errorf("symlink %q points outside the archive: %q", name, target)
		}
		return s.root.Symlink(filepath.FromSlash(target), local)
	case kindHardlink:
		b, err := io.ReadAll(io.LimitReader(data, 4096))
		if err != nil {
			return err
		}
		// A hard link names an earlier entry by its full archive name.
		targetRel, skip, err := s.relPath(string(b))
		if err != nil || skip {
			return fmt.Errorf("hard link %q has an unusable target %q", name, b)
		}
		src, err := s.root.Open(filepath.FromSlash(targetRel))
		if err != nil {
			return fmt.Errorf("hard link %q: %w", name, err)
		}
		defer src.Close()
		return s.writeFile(local, mode, src)
	}
	return s.writeFile(local, mode, data)
}

// writeFile creates the file, failing when it exists: an earlier entry may be a
// symlink, and a duplicate entry is a malformed archive.
func (s *sink) writeFile(name string, mode fs.FileMode, r io.Reader) error {
	perm := fs.FileMode(0o644)
	if mode&0o111 != 0 {
		perm = 0o755
	}
	f, err := s.root.OpenFile(name, os.O_WRONLY|os.O_CREATE|os.O_EXCL, perm)
	if err != nil {
		return err
	}
	if _, err := io.Copy(f, r); err != nil {
		f.Close()
		return err
	}
	return f.Close()
}

// relPath returns the slash-separated path of an entry below the staging
// directory, with the strip directory removed. skip is set for the root and
// for the strip directory's own entry.
func (s *sink) relPath(name string) (rel string, skip bool, err error) {
	rel, err = cleanName(name)
	if err != nil {
		return "", false, err
	}
	if s.strip != "" {
		if rel == s.strip {
			return "", true, nil
		}
		rest, ok := strings.CutPrefix(rel, s.strip+"/")
		if !ok {
			return "", false, fmt.Errorf("entry %q is outside the expected top directory %q", name, s.strip)
		}
		rel = rest
	}
	return rel, rel == "", nil
}

// cleanName turns an archive entry name into a slash-separated relative path
// without "." or empty elements. Backslashes count as separators because
// Windows would treat them so. It rejects names that are absolute, contain
// "..", a colon (drive letters, alternate data streams) or a NUL byte.
func cleanName(name string) (string, error) {
	n := strings.ReplaceAll(name, `\`, "/")
	if strings.ContainsAny(n, ":\x00") {
		return "", fmt.Errorf("entry name %q contains a colon or NUL", name)
	}
	if strings.HasPrefix(n, "/") {
		return "", fmt.Errorf("entry name %q is absolute", name)
	}
	var parts []string
	for _, el := range strings.Split(n, "/") {
		switch el {
		case "", ".":
		case "..":
			return "", fmt.Errorf("entry name %q contains \"..\"", name)
		default:
			parts = append(parts, el)
		}
	}
	return strings.Join(parts, "/"), nil
}
