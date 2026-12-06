package ui

import (
	"os"
	"unsafe"

	"golang.org/x/sys/windows"
)

const cpUTF8 = 65001

var procGetConsoleProcessList = windows.NewLazySystemDLL("kernel32.dll").NewProc("GetConsoleProcessList")

// SetupConsole switches the console input and output code pages to UTF-8 so
// Japanese file names print correctly. The returned function restores the
// previous code pages; the console outlives this process when it was started
// from a shell.
func SetupConsole() (restore func()) {
	outCP, outErr := windows.GetConsoleOutputCP()
	inCP, inErr := windows.GetConsoleCP()
	// Both calls fail when there is no console (output redirected, no console
	// attached); then there is nothing to switch.
	if outErr != nil || inErr != nil {
		return func() {}
	}
	_ = windows.SetConsoleOutputCP(cpUTF8)
	_ = windows.SetConsoleCP(cpUTF8)
	return func() {
		_ = windows.SetConsoleOutputCP(outCP)
		_ = windows.SetConsoleCP(inCP)
	}
}

// OwnsConsole reports whether this process is the only one attached to its
// console, which is the case when it was started by a double-click. The
// console window then closes at exit, so the caller waits for Enter first.
func OwnsConsole() bool {
	var pids [2]uint32
	n, _, _ := procGetConsoleProcessList.Call(uintptr(unsafe.Pointer(&pids[0])), uintptr(len(pids)))
	return n == 1
}

func isTerminal(f *os.File) bool {
	var mode uint32
	return windows.GetConsoleMode(windows.Handle(f.Fd()), &mode) == nil
}
