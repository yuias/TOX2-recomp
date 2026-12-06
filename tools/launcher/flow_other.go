//go:build !windows

package main

import "errors"

// platformSupported reports whether the launcher can build on this system. The
// toolchain, the tool pins and the output for this system are not written yet,
// so the flow stops before it asks the player anything.
func platformSupported() error {
	return errors.New("the build is not supported on this system yet")
}

// bindPlatform leaves the Windows-only steps unset: platformSupported stops the
// run before any of them is called.
func bindPlatform(*steps) {}
