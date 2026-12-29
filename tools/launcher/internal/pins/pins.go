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

// Target is one supported release: the part of config/target.json that the
// launcher validates the player's inputs against. Pup is the same for all.
type Target struct {
	TitleID  string
	Title    string
	EbootBin FilePin
	Pup      FilePin
}

//go:embed target.json
var targetJSON []byte

// LoadTargets returns the target pins embedded in the binary. The embedded file
// is a copy of config/target.json, kept in sync by TestTargetJSONMatchesRepo.
func LoadTargets() ([]Target, error) {
	return ParseTargets(targetJSON)
}

// TitleIDs lists the title IDs for a message: "A", "A and B".
func TitleIDs(targets []Target) string {
	ids := make([]string, len(targets))
	for i, t := range targets {
		ids[i] = t.TitleID
	}
	return strings.Join(ids, " and ")
}

type filePinJSON struct {
	Size   int64  `json:"size"`
	SHA256 string `json:"sha256"`
}

// ParseTargets parses config/target.json. It is also used on the checked-out
// copy, where values are compared instead of bytes so line endings do not
// matter. Keys the launcher does not use are ignored.
func ParseTargets(data []byte) ([]Target, error) {
	var raw struct {
		Targets []struct {
			TitleID  string      `json:"title_id"`
			Title    string      `json:"title"`
			EbootBin filePinJSON `json:"eboot_bin"`
		} `json:"targets"`
		Pup filePinJSON `json:"pup"`
	}
	if err := json.Unmarshal(data, &raw); err != nil {
		return nil, fmt.Errorf("parse target.json: %w", err)
	}
	if len(raw.Targets) == 0 {
		return nil, errors.New("target.json: targets is missing or empty")
	}
	pup, err := raw.Pup.pin("pup")
	if err != nil {
		return nil, err
	}
	targets := make([]Target, len(raw.Targets))
	for i, r := range raw.Targets {
		if r.TitleID == "" {
			return nil, fmt.Errorf("target.json: targets[%d].title_id is missing", i)
		}
		eboot, err := r.EbootBin.pin(r.TitleID + " eboot_bin")
		if err != nil {
			return nil, err
		}
		targets[i] = Target{TitleID: r.TitleID, Title: r.Title, EbootBin: eboot, Pup: pup}
	}
	return targets, nil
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
