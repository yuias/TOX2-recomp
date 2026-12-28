package english

import "encoding/binary"

// sfoParam is one UTF-8 string parameter of a PARAM.SFO and the space reserved
// for it.
type sfoParam struct {
	key    string
	value  string
	maxLen int
}

// installParams are the parameters of the PARAM.SFO the game writes into its
// install folder (cellGameDataCheckCreate2). The category must be GD: a disc
// category (DG) makes the game report its install data as corrupted.
var installParams = []sfoParam{
	{"CATEGORY", "GD", 4},
	{"TITLE", "テイルズ オブ エクシリア2 (インストールデータ)", 128},
	{"TITLE_ID", "BLJS10188", 16},
	{"VERSION", "01.02", 8},
}

func installSFO() []byte { return buildSFO(installParams) }

// buildSFO writes a PARAM.SFO: a 20-byte header, one 16-byte index entry per
// parameter, the NUL-terminated keys padded to 4 bytes, then the values, each
// NUL-terminated and padded to its reserved size. All integers are
// little-endian.
func buildSFO(params []sfoParam) []byte {
	le := binary.LittleEndian
	keysLen := 0
	for _, p := range params {
		keysLen += len(p.key) + 1
	}
	keysLen = (keysLen + 3) &^ 3
	keyStart := 20 + 16*len(params)
	dataStart := keyStart + keysLen
	size := dataStart
	for _, p := range params {
		size += p.maxLen
	}
	out := make([]byte, size)
	copy(out, "\x00PSF")
	le.PutUint32(out[4:], 0x101)
	le.PutUint32(out[8:], uint32(keyStart))
	le.PutUint32(out[12:], uint32(dataStart))
	le.PutUint32(out[16:], uint32(len(params)))
	keyOff, dataOff := 0, 0
	for i, p := range params {
		e := out[20+16*i:]
		le.PutUint16(e[0:], uint16(keyOff))
		le.PutUint16(e[2:], 0x0204)
		le.PutUint32(e[4:], uint32(len(p.value)+1))
		le.PutUint32(e[8:], uint32(p.maxLen))
		le.PutUint32(e[12:], uint32(dataOff))
		copy(out[keyStart+keyOff:], p.key)
		copy(out[dataStart+dataOff:], p.value)
		keyOff += len(p.key) + 1
		dataOff += p.maxLen
	}
	return out
}
