//go:build !windows

package output

import "testing"

// lockForRun is not implemented outside Windows: whether opening a running
// executable for writing fails is a Windows behaviour.
func lockForRun(t *testing.T, path string) func() {
	t.Helper()
	t.Skip("the running-executable probe is tested on Windows only")
	return func() {}
}
