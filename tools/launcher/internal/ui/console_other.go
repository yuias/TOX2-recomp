//go:build !windows

package ui

import "os"

// SetupConsole does nothing here: terminals on this platform already use UTF-8.
func SetupConsole() (restore func()) { return func() {} }

// OwnsConsole is always false: there is no console window that closes with the
// process.
func OwnsConsole() bool { return false }

func isTerminal(f *os.File) bool {
	info, err := f.Stat()
	return err == nil && info.Mode()&os.ModeCharDevice != 0
}
