// Package english builds the English text of the Japanese disc (BLJS10188)
// from the player's own North American disc (BLUS31397) and writes it into the
// game's install folder.
//
// The text of the game is in SDB string tables inside the archive pair
// TLFILE.TLDAT + FILEHEADER.TOFHDB. The Japanese executable loads only the
// .SDBJPN tables, so each one is rebuilt with the English value of every key
// that the North American .SDBENG tables have. The rebuilt tables are stored
// uncompressed (Length == CompressedLength) at the end of an unchanged copy of
// TLFILE.TLDAT, and only the three size and offset fields of their entries are
// changed in FILEHEADER.TOFHDB. Repacking the archive or recompressing the
// tables does not work: the game rejects a rewritten header, and its SPU LZMA
// decoder rejects streams of other LZMA encoders.
//
// The method and the merge rules are those of the English patch by RaeveinFG and
// Raven (merge_all.py and apply_patch.ps1); the result is checked against the
// hashes of their build, so the launcher reproduces it byte for byte without
// carrying any of the game's text. The archive format follows TLTool
// (github.com/DaZombieKiller/TalesOfTools, MIT).
package english

import (
	"bytes"
	"compress/flate"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"strings"

	"github.com/ulikunitz/xz/lzma"
)

// entrySize is the size of one record of the file array.
const entrySize = 40

// maxEntryLength bounds the stored and unpacked size of a text table; the
// largest is far below it.
const maxEntryLength = 16 << 20

// header is a parsed FILEHEADER.TOFHDB of a 32-bit big-endian archive (the PS3
// Tales of Xillia 2).
type header struct {
	data []byte
	// fileArray is the absolute offset of the file array.
	fileArray int64
	files     int
	// hashes lists the (hash, file index) pairs of the hash array in their order.
	// Files that are missing from it are not reachable by name and are ignored,
	// as TLTool's unpack does.
	hashes []hashIndex
}

type hashIndex struct {
	hash  uint32
	index uint32
}

// entry is one record of the file array.
type entry struct {
	length, compressed, offset uint64
	ext                        string
}

func parseHeader(data []byte) (*header, error) {
	if len(data) < 0x28 {
		return nil, errors.New("the file header is too short")
	}
	be := binary.BigEndian
	hashOff := int64(0x08) + int64(be.Uint32(data[0x08:]))
	hashLen := int64(be.Uint32(data[0x0C:]))
	fileOff := int64(0x18) + int64(be.Uint32(data[0x18:]))
	fileLen := int64(be.Uint32(data[0x1C:]))
	if hashOff+hashLen*8 > int64(len(data)) || fileOff+fileLen*entrySize > int64(len(data)) {
		return nil, errors.New("the file header's arrays reach past its end")
	}
	h := &header{data: data, fileArray: fileOff, files: int(fileLen), hashes: make([]hashIndex, hashLen)}
	for i := range h.hashes {
		p := hashOff + int64(i)*8
		h.hashes[i] = hashIndex{be.Uint32(data[p:]), be.Uint32(data[p+4:])}
		if int64(h.hashes[i].index) >= fileLen {
			return nil, fmt.Errorf("hash %08X points at file %d of %d", h.hashes[i].hash, h.hashes[i].index, fileLen)
		}
	}
	return h, nil
}

// entryOffset is the offset of file index's record in the header.
func (h *header) entryOffset(index uint32) int64 { return h.fileArray + int64(index)*entrySize }

func (h *header) entry(index uint32) entry {
	b := h.data[h.entryOffset(index):][:entrySize]
	be := binary.BigEndian
	n := int(b[0x26])
	if n > 9 {
		n = 9
	}
	return entry{
		length:     be.Uint64(b[0x00:]),
		compressed: be.Uint64(b[0x08:]),
		offset:     be.Uint64(b[0x10:]),
		ext:        strings.ToUpper(string(b[0x1C : 0x1C+n])),
	}
}

// table is one file of the archive with its name hash.
type table struct {
	hash  uint32
	index uint32
	entry entry
}

// tables returns the files with extension ext, in the order of their names
// ("$XXXXXXXX.EXT" with the hash in upper-case hex, as TLTool names them).
func (h *header) tables(ext string) []table {
	var out []table
	for _, hi := range h.hashes {
		if e := h.entry(hi.index); e.ext == ext {
			out = append(out, table{hi.hash, hi.index, e})
		}
	}
	// The names sort as their hashes do: same length, upper-case hex.
	sortTables(out)
	return out
}

// read returns the unpacked content of e from the archive data.
func read(dat io.ReaderAt, datSize int64, e entry) ([]byte, error) {
	if e.compressed > maxEntryLength || e.length > maxEntryLength {
		return nil, fmt.Errorf("an entry of %d bytes is larger than a text table", e.compressed)
	}
	if e.offset > uint64(datSize) || e.compressed > uint64(datSize)-e.offset {
		return nil, errors.New("an entry reaches past the end of TLFILE.TLDAT")
	}
	raw := make([]byte, e.compressed)
	if _, err := dat.ReadAt(raw, int64(e.offset)); err != nil {
		return nil, fmt.Errorf("read TLFILE.TLDAT: %w", err)
	}
	if e.length == e.compressed {
		return raw, nil
	}
	out, err := decodeTLZC(raw)
	if err != nil {
		return nil, err
	}
	if uint64(len(out)) != e.length {
		return nil, fmt.Errorf("an entry unpacks to %d bytes instead of %d", len(out), e.length)
	}
	return out, nil
}

// tlzcBlock is the size of the independent LZMA blocks of a type 4 TLZC stream.
const tlzcBlock = 1 << 16

// decodeTLZC unpacks a TLZC container: a 24-byte little-endian header, then a
// raw Deflate stream (type 2) or LZMA in independent 64 KiB blocks (type 4):
// five bytes of LZMA properties, one little-endian u16 compressed size per
// block (0: the block is stored), then the blocks.
func decodeTLZC(b []byte) ([]byte, error) {
	if len(b) < 0x18 || string(b[:4]) != "TLZC" {
		return nil, errors.New("an entry is not a TLZC stream")
	}
	le := binary.LittleEndian
	size := int(le.Uint32(b[0x0C:]))
	if size > maxEntryLength {
		return nil, errors.New("a TLZC stream is larger than a text table")
	}
	payload := b[0x18:]
	switch b[5] {
	case 2:
		out, err := io.ReadAll(io.LimitReader(flate.NewReader(bytes.NewReader(payload)), int64(size)+1))
		if err != nil {
			return nil, fmt.Errorf("deflate: %w", err)
		}
		return out, nil
	case 4:
		return decodeLZMABlocks(payload, size)
	default:
		return nil, fmt.Errorf("unknown TLZC compression %d", b[5])
	}
}

func decodeLZMABlocks(p []byte, size int) ([]byte, error) {
	blocks := (size + tlzcBlock - 1) / tlzcBlock
	if len(p) < 5+2*blocks {
		return nil, errors.New("a TLZC stream is truncated")
	}
	props := p[:5]
	sizes := p[5 : 5+2*blocks]
	p = p[5+2*blocks:]
	out := make([]byte, 0, size)
	for i := range blocks {
		n := min(size-len(out), tlzcBlock)
		stored := int(binary.LittleEndian.Uint16(sizes[2*i:]))
		if stored == 0 {
			if len(p) < n {
				return nil, errors.New("a TLZC stream is truncated")
			}
			out = append(out, p[:n]...)
			p = p[n:]
			continue
		}
		if len(p) < stored {
			return nil, errors.New("a TLZC stream is truncated")
		}
		// Each block is a raw LZMA stream; the classic .lzma header is the
		// properties followed by the unpacked size.
		var hdr [13]byte
		copy(hdr[:5], props)
		binary.LittleEndian.PutUint64(hdr[5:], uint64(n))
		r, err := lzma.NewReader(io.MultiReader(bytes.NewReader(hdr[:]), bytes.NewReader(p[:stored])))
		if err != nil {
			return nil, fmt.Errorf("lzma: %w", err)
		}
		start := len(out)
		out = out[:start+n]
		if _, err := io.ReadFull(r, out[start:]); err != nil {
			return nil, fmt.Errorf("lzma block %d: %w", i, err)
		}
		p = p[stored:]
	}
	return out, nil
}
