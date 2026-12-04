//go:build !windows

package sysdeps

import "errors"

var errUnsupported = errors.New("the GameInput runtime is a Windows component and is not supported on this system")

// DetectGameInput is not supported outside Windows.
func DetectGameInput(msi string) (GameInputStatus, error) {
	return GameInputStatus{}, errUnsupported
}

// InstallGameInput is not supported outside Windows.
func InstallGameInput(msi string) (rebootNeeded bool, err error) {
	return false, errUnsupported
}
