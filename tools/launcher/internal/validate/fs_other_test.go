//go:build !windows

package validate

import (
	"os"
	"testing"
)

// denyCreate makes dir refuse new files. Mode 0555 does not stop root, so the
// test is skipped there.
func denyCreate(t *testing.T, dir string) {
	t.Helper()
	if os.Geteuid() == 0 {
		t.Skip("root ignores directory permissions")
	}
	if err := os.Chmod(dir, 0o555); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.Chmod(dir, 0o755) })
}

// lockForRun is not implemented outside Windows: whether opening a running
// executable for writing fails there differs by system and is not checked.
func lockForRun(t *testing.T, path string) func() {
	t.Helper()
	t.Skip("the running-executable probe is tested on Windows only")
	return nil
}
