// Package output places the built game under <game-dir>/tox2-pvp/ and writes the
// files that make it start without arguments.
package output

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
)

// HddDir returns the directory that holds the save data of the placed game:
// %LOCALAPPDATA%\tox2-pvp\hdd. It sits outside the disc folder because the game's
// virtual file system refuses a writable mount inside the disc folder's mount.
// It is apart from the normal build's %LOCALAPPDATA%\tox2\hdd, so the modded
// game never writes the player's own saves; Place starts it as a copy of them.
func HddDir() (string, error) {
	base := os.Getenv("LOCALAPPDATA")
	if base == "" {
		return "", errors.New("LOCALAPPDATA is not set, so the save data location is unknown")
	}
	if !filepath.IsAbs(base) {
		return "", fmt.Errorf("LOCALAPPDATA (%q) is not an absolute path", base)
	}
	return filepath.Join(base, "tox2-pvp", "hdd"), nil
}

// configKey is one path key of config.json, in the order the file lists them.
type configKey struct {
	name  string
	value any // a string, or a bool for a flag
}

// configKeys returns the keys the placed layout needs. Relative values are
// relative to the directory of config.json (bin/), so moving the game folder
// keeps working. hdd_dir is absolute and stays where the saves are. image is
// the file name of the disc image next to the tox2-pvp folder, or empty when
// the disc folder holds that folder; the game reads an image like the folder.
func configKeys(image, hddDir string) []configKey {
	gameDir := "../.."
	if image != "" {
		gameDir = "../../" + image
	}
	return []configKey{
		{"game_dir", gameDir},
		{"elf", "EBOOT.elf"},
		{"libsre", "libsre.reloc.elf"},
		{"hdd_dir", filepath.ToSlash(hddDir)},
		{"shader_cache", "../shader_cache"},
		// PvP: the first two gamepads are players 1 and 2.
		{"multi_pad", true},
	}
}

// renderConfig returns the text of a new config.json. It is written by hand
// around json.Encoder so the key order is fixed and non-ASCII characters in
// hdd_dir stay UTF-8 instead of becoming escapes.
func renderConfig(keys []configKey) ([]byte, error) {
	var out bytes.Buffer
	out.WriteString("{\n")
	for i, k := range keys {
		var value bytes.Buffer
		enc := json.NewEncoder(&value)
		enc.SetEscapeHTML(false)
		if err := enc.Encode(k.value); err != nil {
			return nil, err
		}
		fmt.Fprintf(&out, "  %q: %s", k.name, bytes.TrimRight(value.Bytes(), "\n"))
		if i < len(keys)-1 {
			out.WriteByte(',')
		}
		out.WriteByte('\n')
	}
	out.WriteString("}\n")
	return out.Bytes(), nil
}

// writeConfig writes config.json only when it does not exist. An existing file
// belongs to the player and to the game's own settings saving, so it is never
// modified; the returned notice names the keys that a new file would set
// differently. The notice is empty when nothing needs to be said.
func writeConfig(path, image, hddDir string) (notice string, err error) {
	keys := configKeys(image, hddDir)
	existing, err := os.ReadFile(path)
	if errors.Is(err, fs.ErrNotExist) {
		text, err := renderConfig(keys)
		if err != nil {
			return "", err
		}
		return "", writeFileAtomic(path, text)
	}
	if err != nil {
		return "", fmt.Errorf("read %s: %w", path, err)
	}

	var current map[string]any
	if err := json.Unmarshal(existing, &current); err != nil {
		return fmt.Sprintf("%s was left unchanged but is not a JSON object (%v). The game may not start without arguments.",
			path, err), nil
	}
	var differing []string
	for _, k := range keys {
		raw, present := current[k.name]
		if !present {
			differing = append(differing, k.name+" (missing)")
			continue
		}
		if want, isString := k.value.(string); isString {
			if got, ok := raw.(string); !ok || strings.ReplaceAll(got, `\`, "/") != want {
				differing = append(differing, k.name)
			}
		} else if raw != k.value {
			differing = append(differing, k.name)
		}
	}
	if len(differing) == 0 {
		return "", nil
	}
	return fmt.Sprintf("%s was left unchanged; it differs from the layout of this version in: %s.",
		path, strings.Join(differing, ", ")), nil
}

// writeFileAtomic writes data to path through path+".tmp" and a rename, so a
// reader never sees a half-written file.
func writeFileAtomic(path string, data []byte) error {
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, data, 0o666); err != nil {
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		os.Remove(tmp)
		return err
	}
	return nil
}

// CopySaves copies the normal build's save data (the tox2 folder next to
// hddDir's tox2-pvp folder) into hddDir when hddDir does not exist yet. The
// originals are only read. It returns a line for the summary, empty when
// nothing was copied.
func CopySaves(hddDir string) (string, error) {
	if _, err := os.Stat(hddDir); err == nil || !errors.Is(err, fs.ErrNotExist) {
		return "", err
	}
	from := filepath.Join(filepath.Dir(filepath.Dir(hddDir)), "tox2", "hdd")
	if info, err := os.Stat(from); err != nil || !info.IsDir() {
		return "", nil
	}
	err := filepath.WalkDir(from, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(from, path)
		if err != nil {
			return err
		}
		dst := filepath.Join(hddDir, rel)
		if d.IsDir() {
			return os.MkdirAll(dst, 0o777)
		}
		if !d.Type().IsRegular() {
			return nil
		}
		data, err := os.ReadFile(path)
		if err != nil {
			return err
		}
		return os.WriteFile(dst, data, 0o666)
	})
	if err != nil {
		return "", fmt.Errorf("copy the saves from %s: %w", from, err)
	}
	return fmt.Sprintf("Your saves were copied from %s to %s; the PvP build uses the copy.", from, hddDir), nil
}
