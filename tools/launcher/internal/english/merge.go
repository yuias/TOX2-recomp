package english

import (
	"encoding/binary"
	"fmt"
	"io"
	"slices"
)

// Stats counts where the values of the rebuilt tables came from.
type Stats struct {
	Tables     int
	FromTwin   int // the paired North American table
	FromGlobal int // another North American table with the same key
	KeptJP     int // no English value: the Japanese one stays
}

// Archive is one disc's archive pair: the parsed header and the data file.
type Archive struct {
	hdr  *header
	dat  io.ReaderAt
	size int64
}

// OpenArchive parses headerData (FILEHEADER.TOFHDB) for the data file dat of
// size bytes (TLFILE.TLDAT).
func OpenArchive(headerData []byte, dat io.ReaderAt, size int64) (*Archive, error) {
	h, err := parseHeader(headerData)
	if err != nil {
		return nil, err
	}
	return &Archive{hdr: h, dat: dat, size: size}, nil
}

// loadTables reads and parses every table with extension ext, keyed by hash,
// and returns the hashes in name order.
func (a *Archive) loadTables(ext string, tick func()) (map[uint32][]pair, []uint32, error) {
	list := a.hdr.tables(ext)
	out := make(map[uint32][]pair, len(list))
	order := make([]uint32, 0, len(list))
	for _, t := range list {
		data, err := read(a.dat, a.size, t.entry)
		if err != nil {
			return nil, nil, fmt.Errorf("$%08X.%s: %w", t.hash, ext, err)
		}
		pairs, err := parseSDB(data)
		if err != nil {
			return nil, nil, fmt.Errorf("$%08X.%s: %w", t.hash, ext, err)
		}
		out[t.hash] = pairs
		order = append(order, t.hash)
		tick()
	}
	return out, order, nil
}

func sortTables(t []table) {
	slices.SortStableFunc(t, func(a, b table) int {
		switch {
		case a.hash < b.hash:
			return -1
		case a.hash > b.hash:
			return 1
		}
		return 0
	})
}

// patch is one rebuilt table: where its record is in the header, its size and
// its position in the appended blob.
type patch struct {
	recordOffset int64
	length       int64
	blobPos      int64
}

// Merge rebuilds every Japanese .SDBJPN table of jp with the English values of
// na and returns the tables as one blob, in name order, with their patches.
//
// A Japanese table is paired with the Japanese .SDBENG table that shares most
// of its keys (their values are empty there, but their names are those of the
// North American tables); the first such table wins a tie. A key takes the value
// of the paired North American table, else the first non-empty value of the key
// in any North American table, else it keeps its Japanese value.
func Merge(jp, na *Archive, progress func(done, total int)) ([]byte, []patch, Stats, error) {
	total := len(jp.hdr.tables("SDBJPN")) + len(jp.hdr.tables("SDBENG")) + len(na.hdr.tables("SDBENG"))
	done := 0
	tick := func() {
		done++
		if progress != nil {
			progress(done, total)
		}
	}
	jpn, jpnOrder, err := jp.loadTables("SDBJPN", tick)
	if err != nil {
		return nil, nil, Stats{}, fmt.Errorf("Japanese disc: %w", err)
	}
	jpeng, jpengOrder, err := jp.loadTables("SDBENG", tick)
	if err != nil {
		return nil, nil, Stats{}, fmt.Errorf("Japanese disc: %w", err)
	}
	eng, engOrder, err := na.loadTables("SDBENG", tick)
	if err != nil {
		return nil, nil, Stats{}, fmt.Errorf("North American disc: %w", err)
	}

	global := map[string]string{}
	for _, name := range engOrder {
		for _, p := range eng[name] {
			if p.value == "" {
				continue
			}
			if _, ok := global[p.key]; !ok {
				global[p.key] = p.value
			}
		}
	}

	// key -> the Japanese .SDBENG tables that contain it, in name order.
	inv := map[string][]uint32{}
	for _, name := range jpengOrder {
		seen := map[string]bool{}
		for _, p := range jpeng[name] {
			if !seen[p.key] {
				seen[p.key] = true
				inv[p.key] = append(inv[p.key], name)
			}
		}
	}

	var blob []byte
	var patches []patch
	var st Stats
	index := make(map[uint32]uint32, len(jp.hdr.hashes))
	for _, hi := range jp.hdr.hashes {
		index[hi.hash] = hi.index
	}
	for _, name := range jpnOrder {
		entries := jpn[name]
		twin := map[string]string{}
		if best, ok := pairTable(entries, inv); ok {
			// A later duplicate key wins, as in a dictionary built from the table.
			for _, p := range eng[best] {
				if p.value != "" {
					twin[p.key] = p.value
				}
			}
		}
		merged := make([]pair, len(entries))
		for i, p := range entries {
			if v, ok := twin[p.key]; ok {
				merged[i] = pair{p.key, v, true}
				st.FromTwin++
			} else if v, ok := global[p.key]; ok {
				merged[i] = pair{p.key, v, true}
				st.FromGlobal++
			} else {
				merged[i] = p
				st.KeptJP++
			}
		}
		data := buildSDB(merged)
		check, err := parseSDB(data)
		if err != nil || !slices.Equal(check, merged) {
			return nil, nil, Stats{}, fmt.Errorf("$%08X.SDBJPN: the rebuilt table does not read back the same", name)
		}
		patches = append(patches, patch{jp.hdr.entryOffset(index[name]), int64(len(data)), int64(len(blob))})
		blob = append(blob, data...)
		st.Tables++
	}
	return blob, patches, st, nil
}

// pairTable returns the Japanese .SDBENG table that contains most of the keys
// of entries, a key counted once per occurrence; the table met first wins a tie.
func pairTable(entries []pair, inv map[string][]uint32) (uint32, bool) {
	count := map[uint32]int{}
	var order []uint32
	for _, p := range entries {
		for _, cand := range inv[p.key] {
			if count[cand] == 0 {
				order = append(order, cand)
			}
			count[cand]++
		}
	}
	if len(order) == 0 {
		return 0, false
	}
	best := order[0]
	for _, c := range order[1:] {
		if count[c] > count[best] {
			best = c
		}
	}
	return best, true
}

// PatchHeader returns a copy of headerData whose rebuilt tables point at the
// blob appended to a data file of base bytes. Each table is stored
// uncompressed: its length and compressed length are both its size.
func PatchHeader(headerData []byte, patches []patch, base int64) []byte {
	out := slices.Clone(headerData)
	be := binary.BigEndian
	for _, p := range patches {
		r := out[p.recordOffset:]
		be.PutUint64(r[0x00:], uint64(p.length))
		be.PutUint64(r[0x08:], uint64(p.length))
		be.PutUint64(r[0x10:], uint64(base+p.blobPos))
	}
	return out
}
