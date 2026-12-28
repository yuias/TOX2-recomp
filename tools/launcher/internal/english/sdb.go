package english

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
)

// pair is one key and its value of an SDB string table. A missing key pointer
// reads as the empty key; hasValue is false when the value pointer is 0.
type pair struct {
	key      string
	value    string
	hasValue bool
}

// parseSDB reads an SDB string table: u32 8, u32 count, count pointer pairs
// (key, value), each pointer self-relative to its own field (0: none), then
// NUL-terminated UTF-8 strings. All integers are big-endian.
func parseSDB(data []byte) ([]pair, error) {
	be := binary.BigEndian
	if len(data) < 8 || be.Uint32(data) != 8 {
		return nil, errors.New("not an SDB string table")
	}
	count := int64(be.Uint32(data[4:]))
	if 8+count*8 > int64(len(data)) {
		return nil, errors.New("an SDB string table is truncated")
	}
	out := make([]pair, count)
	for i := range out {
		field := int64(8 + i*8)
		kp, vp := int64(be.Uint32(data[field:])), int64(be.Uint32(data[field+4:]))
		if kp != 0 {
			s, err := cstring(data, field+kp)
			if err != nil {
				return nil, err
			}
			out[i].key = s
		}
		if vp != 0 {
			s, err := cstring(data, field+4+vp)
			if err != nil {
				return nil, err
			}
			out[i].value, out[i].hasValue = s, true
		}
	}
	return out, nil
}

func cstring(data []byte, pos int64) (string, error) {
	if pos >= int64(len(data)) {
		return "", fmt.Errorf("an SDB string pointer (%d) is past the end", pos)
	}
	end := bytes.IndexByte(data[pos:], 0)
	if end < 0 {
		return "", errors.New("an SDB string has no terminating NUL")
	}
	return string(data[pos : pos+int64(end)]), nil
}

// buildSDB writes pairs as an SDB string table: every key, then its value when
// it has one, in table order.
func buildSDB(pairs []pair) []byte {
	be := binary.BigEndian
	tableEnd := 8 + len(pairs)*8
	size := tableEnd
	for _, p := range pairs {
		size += len(p.key) + 1
		if p.hasValue {
			size += len(p.value) + 1
		}
	}
	out := make([]byte, tableEnd, size)
	be.PutUint32(out, 8)
	be.PutUint32(out[4:], uint32(len(pairs)))
	for i, p := range pairs {
		field := 8 + i*8
		be.PutUint32(out[field:], uint32(len(out)-field))
		out = append(out, p.key...)
		out = append(out, 0)
		if p.hasValue {
			be.PutUint32(out[field+4:], uint32(len(out)-(field+4)))
			out = append(out, p.value...)
			out = append(out, 0)
		}
	}
	return out
}
