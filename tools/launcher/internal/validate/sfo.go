package validate

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
)

// PARAM.SFO layout, as read by tools/tox2_save/sfo.py: a 20-byte header (magic,
// version, key table offset, data table offset, entry count), 16-byte index
// entries, a key table of NUL-terminated names and a data table.
const (
	sfoHeaderSize = 20
	sfoIndexSize  = 16
	sfoFormatUTF8 = 0x0204
)

var sfoMagic = []byte("\x00PSF")

var errSFOTruncated = errors.New("the file is truncated")

// parseSFOStrings returns the text entries (format 0x0204) of a PARAM.SFO.
// Every offset and length is checked against the file size. Entries of other
// formats are not read, so an odd integer or binary entry cannot reject a
// disc whose title ID is readable.
func parseSFOStrings(data []byte) (map[string]string, error) {
	if len(data) < sfoHeaderSize || !bytes.Equal(data[:4], sfoMagic) {
		return nil, errors.New("bad magic")
	}
	keyTable := uint64(binary.LittleEndian.Uint32(data[8:]))
	dataTable := uint64(binary.LittleEndian.Uint32(data[12:]))
	count := uint64(binary.LittleEndian.Uint32(data[16:]))
	size := uint64(len(data))
	if count > (size-sfoHeaderSize)/sfoIndexSize || keyTable > size || dataTable > size {
		return nil, errSFOTruncated
	}

	out := make(map[string]string)
	seen := make(map[string]bool)
	for i := uint64(0); i < count; i++ {
		entry := data[sfoHeaderSize+i*sfoIndexSize:]
		keyOff := uint64(binary.LittleEndian.Uint16(entry[0:]))
		format := binary.LittleEndian.Uint16(entry[2:])
		length := uint64(binary.LittleEndian.Uint32(entry[4:]))
		dataOff := uint64(binary.LittleEndian.Uint32(entry[12:]))

		start := keyTable + keyOff
		if start >= size {
			return nil, fmt.Errorf("entry %d has a key outside the file", i)
		}
		end := bytes.IndexByte(data[start:], 0)
		if end < 0 {
			return nil, fmt.Errorf("entry %d has an unterminated key", i)
		}
		key := string(data[start : start+uint64(end)])
		if seen[key] {
			return nil, fmt.Errorf("the key %q appears more than once", key)
		}
		seen[key] = true

		if format != sfoFormatUTF8 {
			continue
		}
		begin := dataTable + dataOff
		if begin > size || length > size-begin {
			return nil, fmt.Errorf("entry %q has its data outside the file", key)
		}
		raw := data[begin : begin+length]
		if nul := bytes.IndexByte(raw, 0); nul >= 0 {
			raw = raw[:nul]
		}
		out[key] = string(raw)
	}
	return out, nil
}

// TitleID returns the TITLE_ID of a PARAM.SFO held in data.
func TitleID(data []byte) (string, error) {
	strs, err := SFOStrings(data)
	if err != nil {
		return "", err
	}
	return strs["TITLE_ID"], nil
}

// SFOStrings returns the text entries of a PARAM.SFO held in data.
func SFOStrings(data []byte) (map[string]string, error) {
	if len(data) > maxSFOSize {
		return nil, errors.New("PARAM.SFO is too large")
	}
	return parseSFOStrings(data)
}
