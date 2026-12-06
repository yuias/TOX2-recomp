package pins

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"net/url"
	"slices"
)

// Embedded is a file inside a downloaded file that has its own pin, so the
// launcher can read it in place (the Vulkan SDK installer holds archives).
type Embedded struct {
	Name   string `json:"name"`
	Offset int64  `json:"offset"`
	Size   int64  `json:"size"`
	SHA256 string `json:"sha256"`
}

// Tool is one pinned download. Format is "zip", "tar.gz", "tar.zst", or "file"
// for a download that is used as it is. Strip names the top-level directory of
// the archive that is removed while extracting; it is empty when the archive
// has files at its root.
type Tool struct {
	Name     string     `json:"name"`
	Version  string     `json:"version"`
	URL      string     `json:"url"`
	SHA256   string     `json:"sha256"`
	Size     int64      `json:"size"`
	Format   string     `json:"format"`
	Strip    string     `json:"strip,omitempty"`
	Embedded []Embedded `json:"embedded,omitempty"`
}

// toolFormats are the values of Tool.Format that the launcher can handle.
var toolFormats = []string{"zip", "tar.gz", "tar.zst", "file"}

// Tools returns the tool pins of the system the launcher was built for.
func Tools() ([]Tool, error) {
	if len(toolsJSON) == 0 {
		return nil, errors.New("this system has no tool pins yet")
	}
	return parseTools(toolsJSON)
}

// parseTools decodes and checks the tool pin list. A malformed pin is a bug in
// the launcher, so every field the launcher relies on is checked here instead
// of failing in the middle of a download.
func parseTools(data []byte) ([]Tool, error) {
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.DisallowUnknownFields()
	var tools []Tool
	if err := dec.Decode(&tools); err != nil {
		return nil, fmt.Errorf("parse tool pins: %w", err)
	}
	seen := map[string]bool{}
	for i := range tools {
		t := &tools[i]
		if t.Name == "" || seen[t.Name] {
			return nil, fmt.Errorf("tool pin %d: the name %q is empty or repeated", i, t.Name)
		}
		seen[t.Name] = true
		if u, err := url.Parse(t.URL); err != nil || u.Scheme != "https" || u.Host == "" {
			return nil, fmt.Errorf("tool pin %s: the URL is not an https URL", t.Name)
		}
		if !isSHA256(t.SHA256) {
			return nil, fmt.Errorf("tool pin %s: sha256 is not 64 lower-case hex digits", t.Name)
		}
		if t.Size <= 0 {
			return nil, fmt.Errorf("tool pin %s: size is missing or not positive", t.Name)
		}
		if !slices.Contains(toolFormats, t.Format) {
			return nil, fmt.Errorf("tool pin %s: unknown format %q", t.Name, t.Format)
		}
		for _, e := range t.Embedded {
			if e.Name == "" || e.Offset < 0 || e.Size <= 0 || !isSHA256(e.SHA256) {
				return nil, fmt.Errorf("tool pin %s: embedded file %q is incomplete", t.Name, e.Name)
			}
		}
	}
	return tools, nil
}

func isSHA256(s string) bool {
	b, err := hex.DecodeString(s)
	return err == nil && len(b) == 32 && s == hex.EncodeToString(b)
}

// Find returns the pin with the given name.
func Find(tools []Tool, name string) (Tool, error) {
	for _, t := range tools {
		if t.Name == name {
			return t, nil
		}
	}
	return Tool{}, fmt.Errorf("no tool pin named %q", name)
}
