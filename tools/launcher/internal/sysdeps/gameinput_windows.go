package sysdeps

import (
	"errors"
	"fmt"
	"path/filepath"
	"syscall"
	"unsafe"

	"golang.org/x/sys/windows"
)

var (
	msiDLL                   = windows.NewLazySystemDLL("msi.dll")
	procMsiOpenDatabase      = msiDLL.NewProc("MsiOpenDatabaseW")
	procMsiDatabaseOpenView  = msiDLL.NewProc("MsiDatabaseOpenViewW")
	procMsiViewExecute       = msiDLL.NewProc("MsiViewExecute")
	procMsiViewFetch         = msiDLL.NewProc("MsiViewFetch")
	procMsiRecordGetString   = msiDLL.NewProc("MsiRecordGetStringW")
	procMsiCloseHandle       = msiDLL.NewProc("MsiCloseHandle")
	procMsiEnumRelated       = msiDLL.NewProc("MsiEnumRelatedProductsW")
	procMsiQueryProductState = msiDLL.NewProc("MsiQueryProductStateW")
	procMsiGetProductInfo    = msiDLL.NewProc("MsiGetProductInfoW")

	procShellExecuteEx = windows.NewLazySystemDLL("shell32.dll").NewProc("ShellExecuteExW")
)

// msiError converts an msi.dll return value (a Win32 error code) to an error.
func msiError(call string, r uintptr) error {
	if r == 0 {
		return nil
	}
	return fmt.Errorf("%s: %w", call, syscall.Errno(r))
}

func closeHandle(h uint32) {
	procMsiCloseHandle.Call(uintptr(h))
}

// readString calls an msi.dll function that fills a UTF-16 buffer and reports
// ERROR_MORE_DATA with the needed length when the buffer is too small.
func readString(call func(buf *uint16, size *uint32) uintptr) (string, error) {
	size := uint32(64)
	for range 3 {
		buf := make([]uint16, size)
		n := size
		switch r := call(&buf[0], &n); syscall.Errno(r) {
		case 0:
			return windows.UTF16ToString(buf), nil
		case windows.ERROR_MORE_DATA:
			// n is the length without the terminating NUL.
			size = n + 1
		default:
			return "", syscall.Errno(r)
		}
	}
	return "", errors.New("the string kept growing")
}

// readMSIProperties returns the UpgradeCode and ProductVersion of an MSI. The
// database is opened read-only, so the file stays untouched.
func readMSIProperties(path string) (upgradeCode, productVersion string, err error) {
	p, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return "", "", err
	}
	var db uint32
	// A null persist argument is MSIDBOPEN_READONLY.
	r, _, _ := procMsiOpenDatabase.Call(uintptr(unsafe.Pointer(p)), 0, uintptr(unsafe.Pointer(&db)))
	if err := msiError("MsiOpenDatabase "+path, r); err != nil {
		return "", "", err
	}
	defer closeHandle(db)

	q, err := windows.UTF16PtrFromString(
		"SELECT `Property`, `Value` FROM `Property` WHERE `Property`='UpgradeCode' OR `Property`='ProductVersion'")
	if err != nil {
		return "", "", err
	}
	var view uint32
	r, _, _ = procMsiDatabaseOpenView.Call(uintptr(db), uintptr(unsafe.Pointer(q)), uintptr(unsafe.Pointer(&view)))
	if err := msiError("MsiDatabaseOpenView", r); err != nil {
		return "", "", err
	}
	defer closeHandle(view)
	r, _, _ = procMsiViewExecute.Call(uintptr(view), 0)
	if err := msiError("MsiViewExecute", r); err != nil {
		return "", "", err
	}
	for {
		var rec uint32
		r, _, _ = procMsiViewFetch.Call(uintptr(view), uintptr(unsafe.Pointer(&rec)))
		if syscall.Errno(r) == windows.ERROR_NO_MORE_ITEMS {
			break
		}
		if err := msiError("MsiViewFetch", r); err != nil {
			return "", "", err
		}
		field := func(i uintptr) (string, error) {
			return readString(func(buf *uint16, size *uint32) uintptr {
				r, _, _ := procMsiRecordGetString.Call(uintptr(rec), i, uintptr(unsafe.Pointer(buf)),
					uintptr(unsafe.Pointer(size)))
				return r
			})
		}
		name, err1 := field(1)
		value, err2 := field(2)
		closeHandle(rec)
		if err := errors.Join(err1, err2); err != nil {
			return "", "", fmt.Errorf("read the Property table of %s: %w", path, err)
		}
		switch name {
		case "UpgradeCode":
			upgradeCode = value
		case "ProductVersion":
			productVersion = value
		}
	}
	return upgradeCode, productVersion, nil
}

// relatedProducts lists the products registered under an upgrade code.
func relatedProducts(upgradeCode string) ([]string, error) {
	uc, err := windows.UTF16PtrFromString(upgradeCode)
	if err != nil {
		return nil, err
	}
	var products []string
	for i := 0; ; i++ {
		var buf [39]uint16 // a GUID string with braces and the terminating NUL
		r, _, _ := procMsiEnumRelated.Call(uintptr(unsafe.Pointer(uc)), 0, uintptr(i), uintptr(unsafe.Pointer(&buf[0])))
		if syscall.Errno(r) == windows.ERROR_NO_MORE_ITEMS {
			return products, nil
		}
		if err := msiError("MsiEnumRelatedProducts", r); err != nil {
			return nil, err
		}
		products = append(products, windows.UTF16ToString(buf[:]))
	}
}

func productState(productCode string) int {
	pc, err := windows.UTF16PtrFromString(productCode)
	if err != nil {
		return -1
	}
	r, _, _ := procMsiQueryProductState.Call(uintptr(unsafe.Pointer(pc)))
	return int(int32(r))
}

func productVersion(productCode string) (string, error) {
	pc, err := windows.UTF16PtrFromString(productCode)
	if err != nil {
		return "", err
	}
	prop, _ := windows.UTF16PtrFromString("VersionString")
	s, err := readString(func(buf *uint16, size *uint32) uintptr {
		r, _, _ := procMsiGetProductInfo.Call(uintptr(unsafe.Pointer(pc)), uintptr(unsafe.Pointer(prop)),
			uintptr(unsafe.Pointer(buf)), uintptr(unsafe.Pointer(size)))
		return r
	})
	if err != nil {
		return "", fmt.Errorf("MsiGetProductInfo %s: %w", productCode, err)
	}
	return s, nil
}

// DetectGameInput reports whether the GameInput runtime that the MSI at msi
// would install, or a newer one, is registered. It never needs administrator
// rights and does not touch the MSI.
func DetectGameInput(msi string) (GameInputStatus, error) {
	return detectWith(msi, installerAPI{
		readMSI: readMSIProperties,
		related: relatedProducts,
		state:   productState,
		version: productVersion,
	})
}

// shellExecuteInfo is SHELLEXECUTEINFOW; x/sys/windows has no binding for it.
type shellExecuteInfo struct {
	Size       uint32
	Mask       uint32
	Hwnd       windows.Handle
	Verb       *uint16
	File       *uint16
	Parameters *uint16
	Directory  *uint16
	Show       int32
	InstApp    windows.Handle
	IDList     uintptr
	Class      *uint16
	KeyClass   windows.Handle
	HotKey     uint32
	Icon       windows.Handle
	Process    windows.Handle
}

const (
	seeMaskNoCloseProcess = 0x00000040
	seeMaskNoAsync        = 0x00000100
)

// runElevated starts exe with the "runas" verb, which shows the UAC prompt, and
// waits for it to exit. A declined prompt fails with ERROR_CANCELLED.
func runElevated(exe, params string) (uint32, error) {
	verb, _ := windows.UTF16PtrFromString("runas")
	file, err := windows.UTF16PtrFromString(exe)
	if err != nil {
		return 0, err
	}
	args, err := windows.UTF16PtrFromString(params)
	if err != nil {
		return 0, err
	}
	info := shellExecuteInfo{
		Mask:       seeMaskNoCloseProcess | seeMaskNoAsync,
		Verb:       verb,
		File:       file,
		Parameters: args,
		Show:       windows.SW_SHOWNORMAL,
	}
	info.Size = uint32(unsafe.Sizeof(info))
	if r, _, err := procShellExecuteEx.Call(uintptr(unsafe.Pointer(&info))); r == 0 {
		return 0, fmt.Errorf("start %s: %w", exe, err)
	}
	if info.Process == 0 {
		return 0, fmt.Errorf("start %s: no process handle returned", exe)
	}
	defer windows.CloseHandle(info.Process)
	if _, err := windows.WaitForSingleObject(info.Process, windows.INFINITE); err != nil {
		return 0, fmt.Errorf("wait for %s: %w", exe, err)
	}
	var code uint32
	if err := windows.GetExitCodeProcess(info.Process, &code); err != nil {
		return 0, fmt.Errorf("read the exit code of %s: %w", exe, err)
	}
	return code, nil
}

// InstallGameInput runs `msiexec /i <msi> /passive /norestart` elevated and
// waits for it. It returns ErrDeclined (wrapped) when the UAC prompt is
// declined or the installer is cancelled. Any other error is a failed install
// that the caller reports as a warning. A nil error does not prove the runtime
// is registered; the caller detects again.
func InstallGameInput(msi string) (rebootNeeded bool, err error) {
	abs, err := filepath.Abs(msi)
	if err != nil {
		return false, err
	}
	sysDir, err := windows.GetSystemDirectory()
	if err != nil {
		return false, err
	}
	exe := filepath.Join(sysDir, "msiexec.exe")
	return installWith(abs, func(params string) (uint32, error) { return runElevated(exe, params) })
}
