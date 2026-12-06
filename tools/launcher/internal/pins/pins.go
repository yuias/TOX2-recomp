// Package pins holds the data the launcher must know before it has downloaded
// anything: the pinned disc executable and firmware, and later the tool pins.
package pins

import (
	_ "embed"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
)

// FilePin identifies a file by size and SHA-256 (lower-case hex).
type FilePin struct {
	Size   int64
	SHA256 string
}

// Target is the part of config/target.json that the launcher validates the
// player's inputs against.
type Target struct {
	TitleID  string
	EbootBin FilePin
	Pup      FilePin
}

//go:embed target.json
var targetJSON []byte

// LoadTarget returns the target pins embedded in the binary. The embedded file
// is a copy of config/target.json, kept in sync by TestTargetJSONMatchesRepo.
func LoadTarget() (Target, error) {
	return ParseTarget(targetJSON)
}

type filePinJSON struct {
	Size   int64  `json:"size"`
	SHA256 string `json:"sha256"`
}

// ParseTarget parses config/target.json. It is also used on the checked-out
// copy, where values are compared instead of bytes so line endings do not
// matter. Keys the launcher does not use are ignored.
func ParseTarget(data []byte) (Target, error) {
	var raw struct {
		TitleID  string      `json:"title_id"`
		EbootBin filePinJSON `json:"eboot_bin"`
		Pup      filePinJSON `json:"pup"`
	}
	if err := json.Unmarshal(data, &raw); err != nil {
		return Target{}, fmt.Errorf("parse target.json: %w", err)
	}
	if raw.TitleID == "" {
		return Target{}, errors.New("target.json: title_id is missing")
	}
	t := Target{TitleID: raw.TitleID}
	var err error
	if t.EbootBin, err = raw.EbootBin.pin("eboot_bin"); err != nil {
		return Target{}, err
	}
	if t.Pup, err = raw.Pup.pin("pup"); err != nil {
		return Target{}, err
	}
	return t, nil
}

func (f filePinJSON) pin(key string) (FilePin, error) {
	if f.Size <= 0 {
		return FilePin{}, fmt.Errorf("target.json: %s.size is missing or not positive", key)
	}
	sum := strings.ToLower(f.SHA256)
	if b, err := hex.DecodeString(sum); err != nil || len(b) != 32 {
		return FilePin{}, fmt.Errorf("target.json: %s.sha256 is not a 64-digit hex string", key)
	}
	return FilePin{Size: f.Size, SHA256: sum}, nil
}
