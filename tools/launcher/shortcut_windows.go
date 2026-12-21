package main

import (
	"fmt"
	"os/exec"
	"path/filepath"
	"runtime"
	"syscall"
	"unsafe"

	"golang.org/x/sys/windows"
)

// shortcutName is the desktop shortcut's file name, the same on every run so a rebuild replaces it.
const shortcutName = "Tales of Xillia 2 PvP.lnk"

// The shortcut is written by the shell's ShellLink object through IShellLinkW and IPersistFile, called
// through their vtables with no cgo, as internal/ui calls the file dialog. Its wide-string methods keep
// folder names in any language, which the WScript.Shell object does not. Method numbers count from the
// start of each vtable; IUnknown takes 0 to 2.
const (
	vtQueryInterface     = 0
	vtRelease            = 2
	vtSetDescription     = 7  // IShellLinkW
	vtSetWorkingDir      = 9  // IShellLinkW
	vtSetIconLocation    = 17 // IShellLinkW
	vtSetPath            = 20 // IShellLinkW
	vtPersistFileSave    = 6  // IPersistFile
	shortcutDescription  = "Tales of Xillia 2 PvP duel mode"
	shortcutIconResource = 0
)

var (
	clsidShellLink = windows.GUID{
		Data1: 0x00021401, Data2: 0x0000, Data3: 0x0000,
		Data4: [8]byte{0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46},
	}
	iidShellLinkW = windows.GUID{
		Data1: 0x000214F9, Data2: 0x0000, Data3: 0x0000,
		Data4: [8]byte{0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46},
	}
	iidPersistFile = windows.GUID{
		Data1: 0x0000010B, Data2: 0x0000, Data3: 0x0000,
		Data4: [8]byte{0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46},
	}

	procCoCreateInstance = windows.NewLazySystemDLL("ole32.dll").NewProc("CoCreateInstance")
)

// comObject is a pointer to a COM object, whose first word points to its vtable.
type comObject struct{ p unsafe.Pointer }

func (o comObject) call(method int, args ...uintptr) uintptr {
	vtable := *(*unsafe.Pointer)(o.p)
	fn := *(*uintptr)(unsafe.Add(vtable, method*int(unsafe.Sizeof(uintptr(0)))))
	hr, _, _ := syscall.SyscallN(fn, append([]uintptr{uintptr(o.p)}, args...)...)
	return hr
}

func (o comObject) release() { o.call(vtRelease) }

func comFailed(hr uintptr) bool { return int32(hr) < 0 }

// makeShortcut puts a shortcut to exe on the player's desktop, replacing an earlier one.
func makeShortcut(exe string) (string, error) {
	desktop, err := windows.KnownFolderPath(windows.FOLDERID_Desktop, 0)
	if err != nil {
		return "", fmt.Errorf("find the desktop folder: %w", err)
	}
	lnk := filepath.Join(desktop, shortcutName)
	// COM objects belong to the thread that made them.
	done := make(chan error, 1)
	go func() {
		runtime.LockOSThread()
		defer runtime.UnlockOSThread()
		done <- writeShortcut(lnk, exe)
	}()
	if err := <-done; err != nil {
		return "", err
	}
	return lnk, nil
}

func writeShortcut(lnk, exe string) error {
	// S_FALSE (1) means COM was already initialised on this thread; it still needs the matching
	// CoUninitialize.
	if err := windows.CoInitializeEx(0, windows.COINIT_APARTMENTTHREADED); err != nil && err != syscall.Errno(1) {
		return fmt.Errorf("CoInitializeEx: %w", err)
	}
	defer windows.CoUninitialize()

	var obj unsafe.Pointer
	hr, _, _ := procCoCreateInstance.Call(
		uintptr(unsafe.Pointer(&clsidShellLink)), 0, windows.CLSCTX_INPROC_SERVER,
		uintptr(unsafe.Pointer(&iidShellLinkW)), uintptr(unsafe.Pointer(&obj)))
	if comFailed(hr) {
		return fmt.Errorf("CoCreateInstance(ShellLink) failed: HRESULT 0x%08X", uint32(hr))
	}
	link := comObject{obj}
	defer link.release()

	set := func(method int, what, value string, extra ...uintptr) error {
		ptr, err := windows.UTF16PtrFromString(value)
		if err != nil {
			return err
		}
		if hr := link.call(method, append([]uintptr{uintptr(unsafe.Pointer(ptr))}, extra...)...); comFailed(hr) {
			return fmt.Errorf("%s failed: HRESULT 0x%08X", what, uint32(hr))
		}
		return nil
	}
	if err := set(vtSetPath, "SetPath", exe); err != nil {
		return err
	}
	if err := set(vtSetWorkingDir, "SetWorkingDirectory", filepath.Dir(exe)); err != nil {
		return err
	}
	if err := set(vtSetIconLocation, "SetIconLocation", exe, shortcutIconResource); err != nil {
		return err
	}
	if err := set(vtSetDescription, "SetDescription", shortcutDescription); err != nil {
		return err
	}

	var pf unsafe.Pointer
	if hr := link.call(vtQueryInterface, uintptr(unsafe.Pointer(&iidPersistFile)), uintptr(unsafe.Pointer(&pf))); comFailed(hr) {
		return fmt.Errorf("QueryInterface(IPersistFile) failed: HRESULT 0x%08X", uint32(hr))
	}
	file := comObject{pf}
	defer file.release()
	path, err := windows.UTF16PtrFromString(lnk)
	if err != nil {
		return err
	}
	if hr := file.call(vtPersistFileSave, uintptr(unsafe.Pointer(path)), 1); comFailed(hr) {
		return fmt.Errorf("save %s failed: HRESULT 0x%08X", lnk, uint32(hr))
	}
	return nil
}

// startGame starts exe from its own folder and does not wait for it. The game gets no console of its
// own and its own process group, so closing the launcher's window does not end it.
func startGame(exe string) error {
	cmd := exec.Command(exe)
	cmd.Dir = filepath.Dir(exe)
	cmd.SysProcAttr = &syscall.SysProcAttr{CreationFlags: windows.DETACHED_PROCESS | windows.CREATE_NEW_PROCESS_GROUP}
	if err := cmd.Start(); err != nil {
		return err
	}
	return cmd.Process.Release()
}
