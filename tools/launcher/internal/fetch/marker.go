package fetch

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
)

// markerName is the file the repository's fetch scripts write into a verified
// dependency directory; the CMake modules read it back.
const markerName = ".verified-sha256"

// WriteMarker records that the tree in dir came from an archive with the given
// SHA-256. The format is the one of tools/fetch-ffmpeg.ps1: lower-case hex and
// no newline.
func WriteMarker(dir, sha256 string) error {
	sum := strings.ToLower(sha256)
	if len(sum) != 64 || strings.Trim(sum, "0123456789abcdef") != "" {
		return fmt.Errorf("marker value %q is not a SHA-256", sha256)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	return os.WriteFile(filepath.Join(dir, markerName), []byte(sum), 0o644)
}

// MarkerMatches reports whether dir holds a marker for sha256. Like the CMake
// modules, it ignores surrounding whitespace and letter case.
func MarkerMatches(dir, sha256 string) bool {
	want := strings.TrimSpace(sha256)
	b, err := os.ReadFile(filepath.Join(dir, markerName))
	if err != nil || want == "" {
		return false
	}
	return strings.EqualFold(strings.TrimSpace(string(b)), want)
}
