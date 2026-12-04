package workdir

import (
	"errors"
	"math"
	"os"
	"path/filepath"
	"strings"

	"golang.org/x/sys/windows"
)

// defaultRoots lists the default work directories in order of preference. The
// profile directory is first; it may be non-ASCII or long, in which case the
// system drive is used.
func defaultRoots() []string {
	var roots []string
	if appData := os.Getenv("LOCALAPPDATA"); appData != "" {
		roots = append(roots, filepath.Join(appData, "tox2-launcher", "w"))
	}
	drive := os.Getenv("SystemDrive")
	if drive == "" {
		if dir, err := windows.GetSystemDirectory(); err == nil {
			drive = filepath.VolumeName(dir)
		}
	}
	if drive == "" {
		return roots
	}
	// Joined by hand: filepath.Join with a bare drive gives a drive-relative path.
	return append(roots, drive+`\tox2-launcher\w`)
}

// stillActive is the exit code GetExitCodeProcess reports for a running process.
const stillActive = 259

// processAlive reports whether a process with this PID is running. A process
// that cannot be opened for lack of access still exists.
func processAlive(pid int) bool {
	if pid <= 0 || pid > math.MaxInt32 {
		return false
	}
	h, err := windows.OpenProcess(windows.PROCESS_QUERY_LIMITED_INFORMATION, false, uint32(pid))
	if err != nil {
		return errors.Is(err, windows.ERROR_ACCESS_DENIED)
	}
	defer windows.CloseHandle(h)
	var code uint32
	if err := windows.GetExitCodeProcess(h, &code); err != nil {
		return true
	}
	// A terminated process can stay openable while other handles to it exist.
	return code == stillActive
}

// longPathThreshold is the length from which a path gets the \\?\ prefix. It
// is below MAX_PATH, which also counts the terminating NUL and, for a
// directory, the room for a file name.
const longPathThreshold = 240

// volumeInfo returns the volume that holds path and the bytes available to the
// calling user on it. The query goes to the volume root, which always exists
// and is short.
func volumeInfo(path string) (string, uint64, error) {
	if len(path) >= longPathThreshold && filepath.IsAbs(path) && !strings.HasPrefix(path, `\\`) {
		path = `\\?\` + path
	}
	p, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return "", 0, err
	}
	// 32767 characters is the longest path Windows accepts.
	buf := make([]uint16, 32768)
	if err := windows.GetVolumePathName(p, &buf[0], uint32(len(buf))); err != nil {
		return "", 0, err
	}
	var free uint64
	if err := windows.GetDiskFreeSpaceEx(&buf[0], &free, nil, nil); err != nil {
		return "", 0, err
	}
	id := strings.TrimPrefix(windows.UTF16ToString(buf), `\\?\`)
	return strings.ToLower(id), free, nil
}
