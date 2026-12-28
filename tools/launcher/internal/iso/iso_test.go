package iso

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"io/fs"
	"testing"
	"unicode/utf16"
)

// node is a file or folder of a test image. A file with parts is stored as one
// multi-extent record per part.
type node struct {
	name     string
	data     []byte
	parts    int
	children []*node
}

func (n *node) dir() bool { return n.data == nil && n.parts == 0 }

// buildImage writes a minimal ISO 9660 image. With joliet the names are
// UTF-16 and the root is announced in a Joliet supplementary descriptor.
func buildImage(t *testing.T, root *node, joliet bool) []byte {
	t.Helper()
	type placed struct {
		lbas  []uint32
		sizes []uint32
	}
	where := map[*node]*placed{}
	next := uint32(20)
	var dirs []*node
	var walk func(n *node)
	walk = func(n *node) {
		dirs = append(dirs, n)
		where[n] = &placed{lbas: []uint32{next}, sizes: []uint32{sectorSize}}
		next++
		for _, c := range n.children {
			if c.dir() {
				walk(c)
			}
		}
	}
	walk(root)
	var files []*node
	var collect func(n *node)
	collect = func(n *node) {
		for _, c := range n.children {
			if c.dir() {
				collect(c)
				continue
			}
			files = append(files, c)
			parts := max(c.parts, 1)
			p := &placed{}
			chunk := (len(c.data) + parts - 1) / parts
			for i := 0; i < parts; i++ {
				lo := min(i*chunk, len(c.data))
				hi := min(lo+chunk, len(c.data))
				p.lbas = append(p.lbas, next)
				p.sizes = append(p.sizes, uint32(hi-lo))
				next += uint32((hi - lo + sectorSize - 1) / sectorSize)
				if hi == lo {
					next++
				}
			}
			where[c] = p
		}
	}
	collect(root)

	img := make([]byte, int(next)*sectorSize)
	encodeName := func(s string) []byte {
		if !joliet {
			return []byte(s + ";1")
		}
		var b []byte
		for _, u := range utf16.Encode([]rune(s)) {
			b = binary.BigEndian.AppendUint16(b, u)
		}
		return b
	}
	record := func(lba, size uint32, flags byte, name []byte) []byte {
		n := 33 + len(name)
		if n%2 != 0 {
			n++
		}
		r := make([]byte, n)
		r[0] = byte(n)
		binary.LittleEndian.PutUint32(r[2:], lba)
		binary.BigEndian.PutUint32(r[6:], lba)
		binary.LittleEndian.PutUint32(r[10:], size)
		binary.BigEndian.PutUint32(r[14:], size)
		r[25] = flags
		r[32] = byte(len(name))
		copy(r[33:], name)
		return r
	}
	for _, d := range dirs {
		p := where[d]
		var b []byte
		b = append(b, record(p.lbas[0], sectorSize, flagDir, []byte{0})...)
		b = append(b, record(p.lbas[0], sectorSize, flagDir, []byte{1})...)
		for _, c := range d.children {
			cp := where[c]
			if c.dir() {
				name := []byte(c.name)
				if joliet {
					name = encodeName(c.name)
				}
				b = append(b, record(cp.lbas[0], sectorSize, flagDir, name)...)
				continue
			}
			for i := range cp.lbas {
				flags := byte(0)
				if i < len(cp.lbas)-1 {
					flags = flagMultiExtent
				}
				b = append(b, record(cp.lbas[i], cp.sizes[i], flags, encodeName(c.name))...)
			}
		}
		if len(b) > sectorSize {
			t.Fatal("test folder too large")
		}
		copy(img[int(p.lbas[0])*sectorSize:], b)
	}
	for _, f := range files {
		p := where[f]
		off := 0
		for i := range p.lbas {
			copy(img[int(p.lbas[i])*sectorSize:], f.data[off:off+int(p.sizes[i])])
			off += int(p.sizes[i])
		}
	}
	rootRec := record(where[root].lbas[0], sectorSize, flagDir, []byte{0})
	desc := func(lba int, kind byte) []byte {
		s := img[lba*sectorSize : (lba+1)*sectorSize]
		s[0] = kind
		copy(s[1:], "CD001")
		s[6] = 1
		return s
	}
	copy(desc(16, 1)[156:], rootRec)
	lba := 17
	if joliet {
		s := desc(17, 2)
		copy(s[88:], "%/E")
		copy(s[156:], rootRec)
		lba = 18
	}
	desc(lba, 255)
	return img
}

func ps3Tree(sfo, eboot []byte) *node {
	return &node{children: []*node{
		{name: "PS3_DISC.SFB", data: []byte("SFB")},
		{name: "PS3_GAME", children: []*node{
			{name: "PARAM.SFO", data: sfo},
			{name: "USRDIR", children: []*node{
				{name: "EBOOT.BIN", data: eboot},
				{name: "DATA", children: []*node{
					{name: "BIG.DAT", data: bytes.Repeat([]byte("0123456789"), 1000), parts: 3},
					{name: "EMPTY.DAT", data: []byte{}},
				}},
			}},
		}},
	}}
}

func TestOpenReadsTreeAndMultiExtentFiles(t *testing.T) {
	for _, joliet := range []bool{false, true} {
		img, err := Open(bytes.NewReader(buildImage(t, ps3Tree([]byte("\x00PSF"), []byte("SCE\x00")), joliet)))
		if err != nil {
			t.Fatalf("joliet=%v: %v", joliet, err)
		}
		big, ok := img.Find("ps3_game/usrdir/data/big.dat")
		if !ok {
			t.Fatalf("joliet=%v: BIG.DAT not found in %v", joliet, img.Files)
		}
		if big.Size != 10000 || len(big.extents) != 3 {
			t.Errorf("BIG.DAT: size %d, %d extents", big.Size, len(big.extents))
		}
		var got bytes.Buffer
		if _, err := got.ReadFrom(img.Reader(big)); err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(got.Bytes(), bytes.Repeat([]byte("0123456789"), 1000)) {
			t.Error("BIG.DAT content differs")
		}
		if len(img.Files) != 5 || len(img.Dirs) != 3 {
			t.Errorf("%d files, %d folders", len(img.Files), len(img.Dirs))
		}
		if err := CheckPS3(img); err != nil {
			t.Errorf("CheckPS3: %v", err)
		}
	}
}

func TestCheckPS3RefusesEncryptedAndNonPS3Images(t *testing.T) {
	enc, err := Open(bytes.NewReader(buildImage(t, ps3Tree([]byte{0x8e, 1, 2, 3}, []byte("SCE\x00")), false)))
	if err != nil {
		t.Fatal(err)
	}
	if err := CheckPS3(enc); !errors.Is(err, ErrEncrypted) {
		t.Errorf("encrypted: %v", err)
	}
	other, err := Open(bytes.NewReader(buildImage(t, &node{children: []*node{{name: "A.TXT", data: []byte("a")}}}, false)))
	if err != nil {
		t.Fatal(err)
	}
	if err := CheckPS3(other); !errors.Is(err, ErrNotPS3Disc) {
		t.Errorf("not PS3: %v", err)
	}
	if _, err := Open(bytes.NewReader(make([]byte, 40*sectorSize))); !errors.Is(err, ErrNotISO) {
		t.Errorf("zeros: %v", err)
	}
}

func TestDecodeNameRefusesPathsOutsideTheFolder(t *testing.T) {
	for _, bad := range []string{"..", `a\b`, "a/b", "C:", ""} {
		if _, err := decodeName([]byte(bad), false); err == nil {
			t.Errorf("%q accepted", bad)
		}
	}
	if name, err := decodeName([]byte("EBOOT.BIN;1"), false); err != nil || name != "EBOOT.BIN" {
		t.Errorf("got %q, %v", name, err)
	}
}

func TestOpenGivesAFileAndItsSize(t *testing.T) {
	img, err := Open(bytes.NewReader(buildImage(t, ps3Tree([]byte("\x00PSF"), []byte("SCE\x00")), true)))
	if err != nil {
		t.Fatal(err)
	}
	r, size, err := img.Open("PS3_GAME/USRDIR/EBOOT.BIN")
	if err != nil {
		t.Fatal(err)
	}
	defer r.Close()
	var got bytes.Buffer
	if _, err := got.ReadFrom(r); err != nil {
		t.Fatal(err)
	}
	if size != 4 || got.String() != "SCE\x00" {
		t.Errorf("size %d, content %q", size, got.String())
	}
	if _, _, err := img.Open("PS3_GAME/MISSING.BIN"); !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("missing file: %v", err)
	}
}

func TestOpenAtReadsAcrossExtents(t *testing.T) {
	data := []byte("0123456789")
	r := &extentReader{bytes.NewReader(data), []extent{{offset: 6, size: 4}, {offset: 0, size: 3}}}
	buf := make([]byte, 5)
	if n, err := r.ReadAt(buf, 2); err != nil || string(buf[:n]) != "89012" {
		t.Fatalf("got %q, %v", buf[:n], err)
	}
	if n, err := r.ReadAt(buf, 5); !errors.Is(err, io.EOF) || string(buf[:n]) != "12" {
		t.Fatalf("past the end: got %q, %v", buf[:n], err)
	}
}
