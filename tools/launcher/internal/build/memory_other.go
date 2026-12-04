//go:build !windows

package build

import "errors"

// PhysicalMemory returns the installed RAM in bytes.
func PhysicalMemory() (uint64, error) {
	return 0, errors.New("reading the amount of RAM is not supported on this system yet")
}
