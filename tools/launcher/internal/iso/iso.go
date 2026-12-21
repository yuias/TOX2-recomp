// Package iso reads the files of a PS3 disc image (ISO 9660, with Joliet names
// when present), so a player who has an .iso instead of the disc folder can
// use it: the launcher checks the disc and takes EBOOT.BIN from it, and the
// game reads the image itself.
package iso

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path"
	"strings"
	"unicode/utf16"
)

const sectorSize = 2048

// maxDirSize bounds a directory's extent; real PS3 directories are a few
// sectors, and the limit keeps a damaged image from allocating gigabytes.
const maxDirSize = 64 << 20

// maxEntries bounds the number of files and folders for the same reason.
const maxEntries = 1 << 20

// ErrNotISO means the file has no ISO 9660 volume descriptor.
var ErrNotISO = errors.New("not an ISO 9660 disc image")

// File is one file of the image. A file larger than 4 GiB is stored as several
// extents (ISO 9660 multi-extent); they are read one after the other.
type File struct {
	// Path uses forward slashes and is relative to the image root, e.g.
	// "PS3_GAME/USRDIR/EBOOT.BIN".
	Path    string
	Size    int64
	extents []extent
}

type extent struct {
	offset int64
	size   int64
}

// Image is an open disc image.
type Image struct {
	r     io.ReaderAt
	Files []File
	Dirs  []string
}

// Open reads the directory tree of the image in r.
func Open(r io.ReaderAt) (*Image, error) {
	root, joliet, err := findRoot(r)
	if err != nil {
		return nil, err
	}
	img := &Image{r: r}
	if err := img.walk(root, "", joliet, 0); err != nil {
		return nil, err
	}
	return img, nil
}

// Find returns the file with the given path, compared without regard to case
// because ISO 9660 names are upper case while players type any case.
func (img *Image) Find(p string) (File, bool) {
	for _, f := range img.Files {
		if strings.EqualFold(f.Path, p) {
			return f, true
		}
	}
	return File{}, false
}

// Reader returns the content of f.
func (img *Image) Reader(f File) io.Reader {
	readers := make([]io.Reader, 0, len(f.extents))
	for _, e := range f.extents {
		readers = append(readers, io.NewSectionReader(img.r, e.offset, e.size))
	}
	return io.MultiReader(readers...)
}

// Open returns the content and size of the file at path p (see Find); the
// error wraps fs.ErrNotExist when there is no such file. The reader reads
// through the image, which must stay open while it is used.
func (img *Image) Open(p string) (io.ReadCloser, int64, error) {
	f, ok := img.Find(p)
	if !ok {
		return nil, 0, fmt.Errorf("%s in the disc image: %w", p, fs.ErrNotExist)
	}
	return io.NopCloser(img.Reader(f)), f.Size, nil
}

// OpenAt is Open for random access.
func (img *Image) OpenAt(p string) (io.ReaderAt, int64, error) {
	f, ok := img.Find(p)
	if !ok {
		return nil, 0, fmt.Errorf("%s in the disc image: %w", p, fs.ErrNotExist)
	}
	return &extentReader{img.r, f.extents}, f.Size, nil
}

// extentReader reads a file stored as one or more extents of the image.
type extentReader struct {
	r       io.ReaderAt
	extents []extent
}

func (e *extentReader) ReadAt(b []byte, off int64) (int, error) {
	n := 0
	for _, x := range e.extents {
		if len(b) == 0 {
			break
		}
		if off >= x.size {
			off -= x.size
			continue
		}
		k := int(min(int64(len(b)), x.size-off))
		got, err := e.r.ReadAt(b[:k], x.offset+off)
		n += got
		if err != nil && !(errors.Is(err, io.EOF) && got == k) {
			return n, err
		}
		b, off = b[k:], 0
	}
	if len(b) > 0 {
		return n, io.EOF
	}
	return n, nil
}

// ReadHead returns up to n bytes from the start of f.
func (img *Image) ReadHead(f File, n int) ([]byte, error) {
	buf := make([]byte, n)
	got, err := io.ReadFull(img.Reader(f), buf)
	if err != nil && !errors.Is(err, io.ErrUnexpectedEOF) && !errors.Is(err, io.EOF) {
		return nil, err
	}
	return buf[:got], nil
}

type dirRecord struct {
	lba   uint32
	size  uint32
	flags byte
	name  []byte
}

const (
	flagDir         = 0x02
	flagMultiExtent = 0x80
)

// findRoot returns the root directory record, preferring the Joliet one
// because its names keep their case and length.
func findRoot(r io.ReaderAt) (dirRecord, bool, error) {
	var primary *dirRecord
	sector := make([]byte, sectorSize)
	for lba := int64(16); lba < 16+64; lba++ {
		if _, err := r.ReadAt(sector, lba*sectorSize); err != nil {
			break
		}
		if string(sector[1:6]) != "CD001" {
			break
		}
		kind := sector[0]
		if kind == 255 {
			break
		}
		rec, _, err := parseRecord(sector[156 : 156+34])
		if err != nil {
			continue
		}
		switch kind {
		case 1:
			if primary == nil {
				primary = &rec
			}
		case 2:
			esc := sector[88:91]
			if esc[0] == '%' && esc[1] == '/' && (esc[2] == '@' || esc[2] == 'C' || esc[2] == 'E') {
				return rec, true, nil
			}
		}
	}
	if primary == nil {
		return dirRecord{}, false, ErrNotISO
	}
	return *primary, false, nil
}

// parseRecord reads one directory record from the start of b and returns it
// with its length.
func parseRecord(b []byte) (dirRecord, int, error) {
	if len(b) < 34 {
		return dirRecord{}, 0, errors.New("directory record cut short")
	}
	n := int(b[0])
	nameLen := int(b[32])
	if n < 34 || n > len(b) || 33+nameLen > n {
		return dirRecord{}, 0, errors.New("damaged directory record")
	}
	return dirRecord{
		lba:   binary.LittleEndian.Uint32(b[2:6]),
		size:  binary.LittleEndian.Uint32(b[10:14]),
		flags: b[25],
		name:  b[33 : 33+nameLen],
	}, n, nil
}

func (img *Image) walk(dir dirRecord, prefix string, joliet bool, depth int) error {
	if depth > 32 {
		return errors.New("folders nested too deep")
	}
	if dir.size > maxDirSize {
		return fmt.Errorf("folder %q is too large", prefix)
	}
	data := make([]byte, dir.size)
	if _, err := img.r.ReadAt(data, int64(dir.lba)*sectorSize); err != nil {
		return fmt.Errorf("read folder %q: %w", prefix, err)
	}
	var pending *File
	for pos := 0; pos < len(data); {
		if data[pos] == 0 {
			// Records do not cross sectors; the rest of this sector is padding.
			pos = (pos/sectorSize + 1) * sectorSize
			continue
		}
		rec, n, err := parseRecord(data[pos:])
		if err != nil {
			return fmt.Errorf("folder %q: %w", prefix, err)
		}
		pos += n
		if len(rec.name) == 1 && (rec.name[0] == 0 || rec.name[0] == 1) {
			continue
		}
		name, err := decodeName(rec.name, joliet)
		if err != nil {
			return fmt.Errorf("folder %q: %w", prefix, err)
		}
		full := path.Join(prefix, name)
		if len(img.Files)+len(img.Dirs) > maxEntries {
			return errors.New("too many files")
		}
		if rec.flags&flagDir != 0 {
			img.Dirs = append(img.Dirs, full)
			if err := img.walk(rec, full, joliet, depth+1); err != nil {
				return err
			}
			continue
		}
		ext := extent{offset: int64(rec.lba) * sectorSize, size: int64(rec.size)}
		if pending != nil && pending.Path == full {
			pending.extents = append(pending.extents, ext)
			pending.Size += ext.size
		} else {
			if pending != nil {
				return fmt.Errorf("file %q: its last part is missing", pending.Path)
			}
			pending = &File{Path: full, Size: ext.size, extents: []extent{ext}}
		}
		if rec.flags&flagMultiExtent == 0 {
			img.Files = append(img.Files, *pending)
			pending = nil
		}
	}
	if pending != nil {
		return fmt.Errorf("file %q: its last part is missing", pending.Path)
	}
	return nil
}

// decodeName turns a record name into a file name and refuses names that
// could leave the target folder or are invalid on Windows.
func decodeName(raw []byte, joliet bool) (string, error) {
	var name string
	if joliet {
		if len(raw)%2 != 0 {
			return "", errors.New("damaged Joliet name")
		}
		u := make([]uint16, len(raw)/2)
		for i := range u {
			u[i] = binary.BigEndian.Uint16(raw[2*i:])
		}
		name = string(utf16.Decode(u))
	} else {
		name = string(raw)
	}
	if i := strings.IndexByte(name, ';'); i >= 0 {
		name = name[:i]
	}
	name = strings.TrimSuffix(name, ".")
	if name == "" || name == "." || name == ".." || strings.ContainsAny(name, `/\:*?"<>|`) ||
		bytes.IndexFunc([]byte(name), func(r rune) bool { return r < 0x20 }) >= 0 {
		return "", fmt.Errorf("unusable file name %q", name)
	}
	return name, nil
}

// OpenFile opens the image at path.
func OpenFile(p string) (*Image, *os.File, error) {
	f, err := os.Open(p)
	if err != nil {
		return nil, nil, err
	}
	img, err := Open(f)
	if err != nil {
		f.Close()
		return nil, nil, err
	}
	return img, f, nil
}
