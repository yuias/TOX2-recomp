package main

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"tox2-recomp/tools/launcher/internal/iso"
	"tox2-recomp/tools/launcher/internal/validate"
)

// maxImageSFOSize bounds the PARAM.SFO read from a disc image.
const maxImageSFOSize = 1 << 20

// openDisc returns the disc the player selected and a function that closes it.
// A folder is used as it is. An .iso file is opened and read in place: the
// launcher takes EBOOT.BIN from it, and the game reads the image itself, so
// nothing is unpacked. The image stays open until the returned function runs.
func (f *flow) openDisc(gameDir string) (validate.Disc, func(), error) {
	want := f.target.TitleID
	return f.openDiscOf(gameDir, want, func(got string) string {
		return fmt.Sprintf("The disc image is %s. This launcher builds %s (the Japanese disc) only.", got, want)
	})
}

// openDiscOf opens the disc at path, a folder or an .iso, and refuses an image
// whose title ID is not want with the message wrong gives for the one it has.
func (f *flow) openDiscOf(gameDir, want string, wrong func(got string) string) (validate.Disc, func(), error) {
	noClose := func() {}
	info, err := os.Stat(gameDir)
	if err != nil || !info.Mode().IsRegular() || !strings.EqualFold(filepath.Ext(gameDir), ".iso") {
		return validate.FolderDisc(gameDir), noClose, nil
	}
	refuse := func(format string, args ...any) error {
		return &inputsRefusedError{[]validate.Problem{{Path: gameDir, Message: fmt.Sprintf(format, args...)}}}
	}

	img, file, err := iso.OpenFile(gameDir)
	if errors.Is(err, iso.ErrNotISO) {
		return validate.Disc{}, nil, refuse("The file is not a disc image (no ISO 9660 file system).")
	}
	if err != nil {
		return validate.Disc{}, nil, refuse("The disc image cannot be read: %v", err)
	}
	fail := func(err error) (validate.Disc, func(), error) {
		file.Close()
		return validate.Disc{}, nil, err
	}
	if err := iso.CheckPS3(img); err != nil {
		return fail(refuse("%s.", capitalize(err.Error())))
	}
	if msg := imageTitleProblem(img, want, wrong); msg != "" {
		return fail(refuse("%s", msg))
	}
	f.say("Disc image: %s (read in place, nothing is unpacked)", gameDir)
	openAt := func(rel string) (validate.ReadAtCloser, int64, error) {
		r, size, err := img.OpenAt(rel)
		if err != nil {
			return nil, 0, err
		}
		return nopCloser{r}, size, nil
	}
	disc := validate.Disc{Path: gameDir, Root: filepath.Dir(gameDir), Image: true, Open: img.Open, OpenAt: openAt}
	return disc, func() { file.Close() }, nil
}

// imageTitleProblem checks the title ID first, so a disc of another region is
// refused with a message that names the region instead of a hash mismatch.
func imageTitleProblem(img *iso.Image, want string, wrong func(got string) string) string {
	sfo, _ := img.Find("PS3_GAME/PARAM.SFO")
	if sfo.Size > maxImageSFOSize {
		return "PARAM.SFO in the disc image is too large to be a PARAM.SFO."
	}
	data, err := img.ReadHead(sfo, int(sfo.Size))
	if err != nil {
		return fmt.Sprintf("PARAM.SFO in the disc image cannot be read: %v", err)
	}
	got, err := validate.TitleID(data)
	if err != nil {
		return fmt.Sprintf("PARAM.SFO in the disc image is not valid (%v).", err)
	}
	if got != want {
		return wrong(got)
	}
	return ""
}

// nopCloser is a file of a disc image: the image itself is closed once, by the
// function openDisc returns.
type nopCloser struct{ io.ReaderAt }

func (nopCloser) Close() error { return nil }

func capitalize(s string) string {
	if s == "" {
		return s
	}
	return strings.ToUpper(s[:1]) + s[1:]
}
