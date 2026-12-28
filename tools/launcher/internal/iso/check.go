package iso

import (
	"bytes"
	"errors"
	"fmt"
)

// ErrNotPS3Disc means the image has no PS3_GAME/PARAM.SFO.
var ErrNotPS3Disc = errors.New("the disc image is not a PS3 game disc (PS3_GAME/PARAM.SFO is missing)")

// ErrEncrypted means the file tree is readable but the file contents are not,
// which is how a 1:1 dump of a PS3 disc looks: only the folder structure is
// stored unencrypted.
var ErrEncrypted = errors.New("the disc image is encrypted (a 1:1 disc dump); " +
	"use a decrypted ISO or the decrypted disc folder")

// CheckPS3 checks that the image holds a PS3 game whose files can be read.
func CheckPS3(img *Image) error {
	sfo, ok := img.Find("PS3_GAME/PARAM.SFO")
	if !ok {
		return ErrNotPS3Disc
	}
	head, err := img.ReadHead(sfo, 4)
	if err != nil {
		return fmt.Errorf("read PARAM.SFO: %w", err)
	}
	if !bytes.Equal(head, []byte("\x00PSF")) {
		return ErrEncrypted
	}
	eboot, ok := img.Find("PS3_GAME/USRDIR/EBOOT.BIN")
	if !ok {
		return errors.New("the disc image has no PS3_GAME/USRDIR/EBOOT.BIN")
	}
	head, err = img.ReadHead(eboot, 4)
	if err != nil {
		return fmt.Errorf("read EBOOT.BIN: %w", err)
	}
	if !bytes.Equal(head, []byte("SCE\x00")) {
		return ErrEncrypted
	}
	return nil
}
