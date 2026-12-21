package english

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
)

// The archives the English text is built from and the result, identified by
// their SHA-256. Only the hashes are known here, not the data.
const (
	jpHeaderSHA = "22f6ab2c7e10649b15485212204b0400ab7fa5076558ec5959cbe775c8f7451d"
	jpDataSHA   = "f347e02c82b3f1962246d8193dae0c17bd5cf30014a7ca406e5656abeced1723"
	jpDataSize  = 3017411417
	naHeaderSHA = "2fb98c34b57da8da35ee23dacb4e456167e7fb4a9a89f6a648f446eeb68d0308"
	naDataSize  = 3099278863

	// The rebuilt tables and the patched header of the English patch's build.
	blobSHA          = "ed043a5ff73f851183448175f9488e6024fc42927c25f9eda45c8c21ef163ca8"
	blobSize         = 7291304
	patchedHeaderSHA = "1c7ffffa32f60832a3ebc022632b1cd1bd5a431487630967440559f5b8b24af7"
)

// The archive pair in USRDIR, as paths below the disc root.
const (
	HeaderPath = "PS3_GAME/USRDIR/FILEHEADER.TOFHDB"
	DataPath   = "PS3_GAME/USRDIR/TLFILE.TLDAT"
	iconPath   = "PS3_GAME/ICON0.PNG"
)

// maxHeaderSize bounds the FILEHEADER.TOFHDB that is read into memory.
const maxHeaderSize = 32 << 20

// ReadAtCloser is a file of a disc folder or a disc image.
type ReadAtCloser interface {
	io.ReaderAt
	io.Closer
}

// Opener opens a file of a disc by its path below the disc root (forward
// slashes) and returns its size.
type Opener func(rel string) (ReadAtCloser, int64, error)

// Disc is one checked disc: its header, read into memory, and its data file.
type Disc struct {
	open   Opener
	header []byte
	dat    ReadAtCloser
	size   int64
}

// Close closes the data file.
func (d *Disc) Close() error { return d.dat.Close() }

// ErrWrongDisc means an archive is not the one the English text is built from.
var ErrWrongDisc = errors.New("the archive is not the expected one")

// OpenJapanese checks and opens the archive pair of the Japanese disc.
func OpenJapanese(open Opener) (*Disc, error) {
	return openDisc(open, jpHeaderSHA, jpDataSize)
}

// OpenNorthAmerican checks and opens the archive pair of the North American disc.
func OpenNorthAmerican(open Opener) (*Disc, error) {
	return openDisc(open, naHeaderSHA, naDataSize)
}

func openDisc(open Opener, headerSHA string, dataSize int64) (*Disc, error) {
	hf, hsize, err := open(HeaderPath)
	if err != nil {
		return nil, err
	}
	defer hf.Close()
	if hsize > maxHeaderSize {
		return nil, fmt.Errorf("FILEHEADER.TOFHDB: %w (%d bytes)", ErrWrongDisc, hsize)
	}
	header := make([]byte, hsize)
	if _, err := hf.ReadAt(header, 0); err != nil && !(errors.Is(err, io.EOF) && hsize == 0) {
		return nil, fmt.Errorf("read FILEHEADER.TOFHDB: %w", err)
	}
	if sum := sha256.Sum256(header); hex.EncodeToString(sum[:]) != headerSHA {
		return nil, fmt.Errorf("FILEHEADER.TOFHDB: %w (a different SHA-256)", ErrWrongDisc)
	}
	dat, size, err := open(DataPath)
	if err != nil {
		return nil, err
	}
	if size != dataSize {
		dat.Close()
		return nil, fmt.Errorf("TLFILE.TLDAT: %w (%d bytes instead of %d)", ErrWrongDisc, size, dataSize)
	}
	return &Disc{open: open, header: header, dat: dat, size: size}, nil
}

// Patch is the English text, ready to be written: the tables to append and the
// header that points at them.
type Patch struct {
	Blob   []byte
	Header []byte
	Stats  Stats
}

// Build merges the text of the two discs and checks the result against the
// English patch's build.
func Build(jp, na *Disc, progress func(done, total int)) (*Patch, error) {
	ja, err := OpenArchive(jp.header, jp.dat, jp.size)
	if err != nil {
		return nil, fmt.Errorf("Japanese disc: %w", err)
	}
	nh, err := OpenArchive(na.header, na.dat, na.size)
	if err != nil {
		return nil, fmt.Errorf("North American disc: %w", err)
	}
	blob, patches, st, err := Merge(ja, nh, progress)
	if err != nil {
		return nil, err
	}
	if sum := sha256.Sum256(blob); len(blob) != blobSize || hex.EncodeToString(sum[:]) != blobSHA {
		return nil, fmt.Errorf("the English text came out different from the English patch's build (%d bytes)", len(blob))
	}
	header := PatchHeader(jp.header, patches, jp.size)
	if sum := sha256.Sum256(header); hex.EncodeToString(sum[:]) != patchedHeaderSHA {
		return nil, errors.New("the patched FILEHEADER.TOFHDB came out different from the English patch's build")
	}
	return &Patch{Blob: blob, Header: header, Stats: st}, nil
}

// InstallDir is the game's install folder below the hdd directory (dev_hdd0's
// parent, as config.json's hdd_dir).
func InstallDir(hddDir string) string {
	return filepath.Join(hddDir, "dev_hdd0", "game", "BLJS10188_INSTALL")
}

// Installed reports whether the install folder already holds the English text.
func Installed(hddDir string) bool {
	usr := filepath.Join(InstallDir(hddDir), "USRDIR")
	info, err := os.Stat(filepath.Join(usr, "TLFILE.TLDAT"))
	if err != nil || info.Size() != jpDataSize+blobSize {
		return false
	}
	if _, err := os.Stat(filepath.Join(InstallDir(hddDir), "PARAM.SFO")); err != nil {
		return false
	}
	header, err := os.ReadFile(filepath.Join(usr, "FILEHEADER.TOFHDB"))
	if err != nil {
		return false
	}
	sum := sha256.Sum256(header)
	return hex.EncodeToString(sum[:]) == patchedHeaderSHA
}

// Install writes the game's install folder (what the game copies from the disc
// on its first start) with the English text: TLFILE.TLDAT with the tables
// appended, the patched FILEHEADER.TOFHDB, the disc's ICON0.PNG and the
// install PARAM.SFO the game writes. An existing install is replaced. Its
// PARAM.SFO is removed first and written last, so an interrupted run leaves no
// folder the game takes for complete. bytes reports the progress of the copy.
func Install(hddDir string, jp *Disc, p *Patch, bytesDone func(done, total int64)) error {
	dir := InstallDir(hddDir)
	usr := filepath.Join(dir, "USRDIR")
	if err := os.MkdirAll(usr, 0o755); err != nil {
		return err
	}
	sfo := filepath.Join(dir, "PARAM.SFO")
	if err := os.Remove(sfo); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}

	total := jp.size + int64(len(p.Blob))
	err := writeFile(filepath.Join(usr, "TLFILE.TLDAT"), func(w io.Writer) error {
		h := sha256.New()
		src := io.NewSectionReader(jp.dat, 0, jp.size)
		if _, err := copyCounted(io.MultiWriter(w, h), src, 0, total, bytesDone); err != nil {
			return fmt.Errorf("copy TLFILE.TLDAT: %w", err)
		}
		if hex.EncodeToString(h.Sum(nil)) != jpDataSHA {
			return fmt.Errorf("TLFILE.TLDAT of the Japanese disc: %w (a different SHA-256)", ErrWrongDisc)
		}
		_, err := copyCounted(w, bytes.NewReader(p.Blob), jp.size, total, bytesDone)
		return err
	})
	if err != nil {
		return err
	}
	if err := writeFile(filepath.Join(usr, "FILEHEADER.TOFHDB"), func(w io.Writer) error {
		_, err := w.Write(p.Header)
		return err
	}); err != nil {
		return err
	}
	icon, _, err := jp.open(iconPath)
	if err != nil {
		return err
	}
	defer icon.Close()
	if err := writeFile(filepath.Join(dir, "ICON0.PNG"), func(w io.Writer) error {
		_, err := io.Copy(w, io.NewSectionReader(icon, 0, 1<<24))
		return err
	}); err != nil {
		return err
	}
	return writeFile(sfo, func(w io.Writer) error {
		_, err := w.Write(installSFO())
		return err
	})
}

// writeFile writes path through a temporary file next to it, so a failed write
// leaves no partial file under the final name.
func writeFile(path string, fill func(io.Writer) error) error {
	tmp := path + ".tmp"
	f, err := os.Create(tmp)
	if err != nil {
		return err
	}
	if err := fill(f); err != nil {
		f.Close()
		os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		os.Remove(tmp)
		return err
	}
	return nil
}

func copyCounted(w io.Writer, r io.Reader, start, total int64, report func(done, total int64)) (int64, error) {
	buf := make([]byte, 4<<20)
	n := int64(0)
	for {
		k, err := r.Read(buf)
		if k > 0 {
			if _, werr := w.Write(buf[:k]); werr != nil {
				return n, werr
			}
			n += int64(k)
			if report != nil {
				report(start+n, total)
			}
		}
		if errors.Is(err, io.EOF) {
			return n, nil
		}
		if err != nil {
			return n, err
		}
	}
}
