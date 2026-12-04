// Package build prepares and runs the build of the game: the dependencies the
// repository pins itself, and the command sequence that produces tox2_game.
package build

import (
	"context"
	"fmt"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"strings"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// These are variables so tests can point the downloads at a local server. The
// URL schemes are those of tools/fetch-ffmpeg.ps1 and tools/fetch-gameinput.ps1.
var (
	// ffmpegReleaseBase is followed by /<tag>/<asset>.
	ffmpegReleaseBase = "https://github.com/GyanD/codexffmpeg/releases/download"
	// gameInputBase is followed by /<version>/microsoft.gameinput.<version>.nupkg.
	gameInputBase = "https://api.nuget.org/v3-flatcontainer/microsoft.gameinput"
)

// ffmpegPin and gameInputPin hold the values of cmake/ffmpeg.cmake and
// cmake/gameinput.cmake. The CMake modules and the fetch scripts of the
// repository read the same files, so the launcher does not keep copies.
type ffmpegPin struct{ Tag, Asset, SHA256 string }

type gameInputPin struct{ Version, SHA256 string }

// readPin extracts one value from a pin file with the expression of the fetch
// scripts: set(NAME "value"), where the value matches pattern.
func readPin(text, file, name, pattern string) (string, error) {
	re, err := regexp.Compile(`set\(\s*` + regexp.QuoteMeta(name) + `\s+"(` + pattern + `)"\s*\)`)
	if err != nil {
		return "", err
	}
	m := re.FindStringSubmatch(text)
	if m == nil {
		return "", fmt.Errorf("%s is missing or malformed in %s", name, file)
	}
	return m[1], nil
}

func readFFmpegPin(src string) (ffmpegPin, error) {
	const file = "cmake/ffmpeg.cmake"
	b, err := os.ReadFile(filepath.Join(src, filepath.FromSlash(file)))
	if err != nil {
		return ffmpegPin{}, fmt.Errorf("read the FFmpeg pin: %w", err)
	}
	text := string(b)
	var pin ffmpegPin
	if pin.Tag, err = readPin(text, file, "TOX2_FFMPEG_RELEASE_TAG", `[0-9][0-9.]*`); err != nil {
		return ffmpegPin{}, err
	}
	if pin.Asset, err = readPin(text, file, "TOX2_FFMPEG_ASSET", `[A-Za-z0-9._-]+\.zip`); err != nil {
		return ffmpegPin{}, err
	}
	if pin.SHA256, err = readPin(text, file, "TOX2_FFMPEG_SHA256", `[0-9A-Fa-f]{64}`); err != nil {
		return ffmpegPin{}, err
	}
	pin.SHA256 = strings.ToLower(pin.SHA256)
	// The pattern allows names made of dots only, which would place the tree
	// outside generated/deps/ffmpeg.
	if stem := strings.TrimSuffix(pin.Asset, ".zip"); strings.Trim(stem, ".") == "" {
		return ffmpegPin{}, fmt.Errorf("TOX2_FFMPEG_ASSET %q in %s is not a usable file name", pin.Asset, file)
	}
	return pin, nil
}

func readGameInputPin(src string) (gameInputPin, error) {
	const file = "cmake/gameinput.cmake"
	b, err := os.ReadFile(filepath.Join(src, filepath.FromSlash(file)))
	if err != nil {
		return gameInputPin{}, fmt.Errorf("read the GameInput pin: %w", err)
	}
	text := string(b)
	var pin gameInputPin
	if pin.Version, err = readPin(text, file, "TOX2_GAMEINPUT_VERSION", `[0-9]+\.[0-9]+\.[0-9]+`); err != nil {
		return gameInputPin{}, err
	}
	if pin.SHA256, err = readPin(text, file, "TOX2_GAMEINPUT_SHA256", `[0-9A-Fa-f]{64}`); err != nil {
		return gameInputPin{}, err
	}
	pin.SHA256 = strings.ToLower(pin.SHA256)
	return pin, nil
}

// FetchRepoDeps downloads and unpacks the FFmpeg build and the GameInput NuGet
// package that the checkout in src pins, into the directories and with the
// markers that cmake/Media.cmake and cmake/Input.cmake expect (the result of
// tools/fetch-ffmpeg.ps1 and tools/fetch-gameinput.ps1). The pins hold a hash
// only, so a download that is gone or differs returns an error wrapping
// fetch.ErrOutdated. A tree whose marker still matches is kept and nothing is
// downloaded for it.
//
// It returns the path of redist/GameInputRedist.msi in the unpacked package.
func FetchRepoDeps(ctx context.Context, src string, d workdir.Dir, p ui.Progress) (gameInputMSI string, err error) {
	ff, err := readFFmpegPin(src)
	if err != nil {
		return "", err
	}
	gi, err := readGameInputPin(src)
	if err != nil {
		return "", err
	}

	stem := strings.TrimSuffix(ff.Asset, ".zip")
	err = fetchTree(ctx, p, d, treeSpec{
		label:    "FFmpeg",
		url:      ffmpegReleaseBase + "/" + ff.Tag + "/" + ff.Asset,
		sha256:   ff.SHA256,
		dir:      filepath.Join(src, "generated", "deps", "ffmpeg", stem),
		strip:    stem,
		required: []string{"bin", "include/libavcodec/avcodec.h", "LICENSE"},
	})
	if err != nil {
		return "", err
	}

	dir := filepath.Join(src, "generated", "deps", "gameinput", gi.Version)
	err = fetchTree(ctx, p, d, treeSpec{
		label:  "GameInput",
		url:    gameInputBase + "/" + gi.Version + "/microsoft.gameinput." + gi.Version + ".nupkg",
		sha256: gi.SHA256,
		dir:    dir,
		required: []string{"native/include/GameInput.h", "native/lib/x64/GameInput.lib", "LICENSE.txt",
			"NOTICE.txt", "redist/GameInputRedist.msi"},
	})
	if err != nil {
		return "", err
	}
	return filepath.Join(dir, "redist", "GameInputRedist.msi"), nil
}

// treeSpec describes one zip that becomes a verified tree under generated/deps.
type treeSpec struct {
	label    string
	url      string
	sha256   string
	dir      string   // the final directory, which receives the marker
	strip    string   // top directory inside the zip, or empty
	required []string // slash-separated paths that must exist in dir
}

func fetchTree(ctx context.Context, p ui.Progress, d workdir.Dir, s treeSpec) error {
	if fetch.MarkerMatches(s.dir, s.sha256) && missingFile(s.dir, s.required) == "" {
		return nil
	}
	archive := filepath.Join(d.Downloads(), path.Base(s.url))
	p.Step("Downloading " + s.label)
	err := fetch.Download(ctx, s.url, archive, fetch.Pin{SHA256: s.sha256}, p)
	p.Done()
	if err != nil {
		return fmt.Errorf("%s: %w", s.label, err)
	}

	p.Step("Unpacking " + s.label)
	defer p.Done()
	if err := fetch.Extract(archive, s.dir, "zip", s.strip); err != nil {
		return fmt.Errorf("%s: %w", s.label, err)
	}
	if missing := missingFile(s.dir, s.required); missing != "" {
		// Without a marker CMake refuses the tree, and the next run extracts again.
		os.RemoveAll(s.dir)
		return fmt.Errorf("%s: the archive does not contain %q", s.label, missing)
	}
	if err := fetch.WriteMarker(s.dir, s.sha256); err != nil {
		return fmt.Errorf("%s: %w", s.label, err)
	}
	return nil
}

// missingFile returns the first required path that does not exist in dir, or
// the empty string.
func missingFile(dir string, required []string) string {
	for _, rel := range required {
		if _, err := os.Stat(filepath.Join(dir, filepath.FromSlash(rel))); err != nil {
			return rel
		}
	}
	return ""
}
