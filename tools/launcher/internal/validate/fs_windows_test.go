package validate

import (
	"runtime"
	"testing"

	"golang.org/x/sys/windows"
)

// Directory access rights that x/sys/windows does not export.
const (
	fileAddFile         = 0x2
	fileAddSubdirectory = 0x4
)

// denyCreate adds a deny ACE for Everyone that blocks creating files and
// subdirectories in dir. The read-only attribute does not block file creation
// in a directory, so only an ACL reproduces a folder the player cannot write.
func denyCreate(t *testing.T, dir string) {
	t.Helper()
	sd, err := windows.GetNamedSecurityInfo(dir, windows.SE_FILE_OBJECT, windows.DACL_SECURITY_INFORMATION)
	if err != nil {
		t.Fatal(err)
	}
	oldDACL, _, err := sd.DACL()
	if err != nil {
		t.Fatal(err)
	}
	everyone, err := windows.CreateWellKnownSid(windows.WinWorldSid)
	if err != nil {
		t.Fatal(err)
	}
	deny := []windows.EXPLICIT_ACCESS{{
		AccessPermissions: fileAddFile | fileAddSubdirectory,
		AccessMode:        windows.DENY_ACCESS,
		Inheritance:       windows.NO_INHERITANCE,
		Trustee: windows.TRUSTEE{
			TrusteeForm:  windows.TRUSTEE_IS_SID,
			TrusteeType:  windows.TRUSTEE_IS_WELL_KNOWN_GROUP,
			TrusteeValue: windows.TrusteeValueFromSID(everyone),
		},
	}}
	newDACL, err := windows.ACLFromEntries(deny, oldDACL)
	if err != nil {
		t.Fatal(err)
	}
	if err := windows.SetNamedSecurityInfo(dir, windows.SE_FILE_OBJECT, windows.DACL_SECURITY_INFORMATION,
		nil, nil, newDACL, nil); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		_ = windows.SetNamedSecurityInfo(dir, windows.SE_FILE_OBJECT, windows.DACL_SECURITY_INFORMATION,
			nil, nil, oldDACL, nil)
		// sd owns the memory behind oldDACL.
		runtime.KeepAlive(sd)
	})
}

// lockForRun opens path without write sharing, which is the state Windows
// puts a running executable in.
func lockForRun(t *testing.T, path string) func() {
	t.Helper()
	name, err := windows.UTF16PtrFromString(path)
	if err != nil {
		t.Fatal(err)
	}
	h, err := windows.CreateFile(name, windows.GENERIC_READ, windows.FILE_SHARE_READ, nil,
		windows.OPEN_EXISTING, windows.FILE_ATTRIBUTE_NORMAL, 0)
	if err != nil {
		t.Fatal(err)
	}
	return func() { windows.CloseHandle(h) }
}
