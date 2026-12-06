//go:build !windows

package workdir

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"syscall"
)

// defaultRoots lists the default work directories in order of preference.
func defaultRoots() []string {
	var roots []string
	if cache, err := os.UserCacheDir(); err == nil {
		roots = append(roots, filepath.Join(cache, "tox2-launcher", "w"))
	}
	return append(roots, filepath.Join(os.TempDir(), "tox2-launcher", "w"))
}

// processAlive reports whether a process with this PID exists. EPERM means it
// exists but belongs to another user.
func processAlive(pid int) bool {
	if pid <= 0 {
		return false
	}
	err := syscall.Kill(pid, 0)
	return err == nil || errors.Is(err, syscall.EPERM)
}

// volumeInfo returns the device that holds path and the bytes available to an
// unprivileged user on it.
func volumeInfo(path string) (string, uint64, error) {
	var fsStat syscall.Statfs_t
	if err := syscall.Statfs(path, &fsStat); err != nil {
		return "", 0, err
	}
	var st syscall.Stat_t
	if err := syscall.Stat(path, &st); err != nil {
		return "", 0, err
	}
	return fmt.Sprint(uint64(st.Dev)), uint64(fsStat.Bavail) * uint64(fsStat.Bsize), nil
}
