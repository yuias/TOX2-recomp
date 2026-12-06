// Package sysdeps detects and installs the system-wide components the game
// needs. The only one is the GameInput runtime.
package sysdeps

import (
	"errors"
	"fmt"
	"strconv"
	"strings"
	"syscall"
)

// ErrDeclined is returned by InstallGameInput when the player declined the
// UAC prompt or cancelled the installer. The caller continues with a warning.
var ErrDeclined = errors.New("the GameInput runtime install was declined")

// GameInputStatus is the result of DetectGameInput.
type GameInputStatus struct {
	Installed bool
	// Version is the highest registered version that satisfies the pinned
	// package. It is empty when Installed is false.
	Version string
}

// Windows error and msiexec exit codes the install mapping distinguishes.
const (
	exitCancelled     = 1223 // ERROR_CANCELLED: the UAC prompt was declined
	exitUserExit      = 1602 // ERROR_INSTALL_USEREXIT
	exitAlreadyActive = 1618 // ERROR_INSTALL_ALREADY_RUNNING
	exitRebootNeeded  = 3010 // ERROR_SUCCESS_REBOOT_REQUIRED, which reports success
)

// installedState is INSTALLSTATE_DEFAULT: the product is installed and usable.
// Advertised or broken registrations have other values.
const installedState = 5

// installerAPI is the part of the Windows Installer API that detection uses.
// Tests replace it with a fake.
type installerAPI struct {
	// readMSI returns the UpgradeCode and ProductVersion properties of an MSI.
	readMSI func(path string) (upgradeCode, productVersion string, err error)
	// related lists the product codes registered under an upgrade code.
	related func(upgradeCode string) ([]string, error)
	// state is the install state of a product code.
	state func(productCode string) int
	// version is the VersionString of a registered product.
	version func(productCode string) (string, error)
}

// version holds the four fields of a Windows Installer version.
type version [4]uint32

// parseVersion parses "major.minor.build" with an optional fourth field.
func parseVersion(s string) (version, bool) {
	var v version
	fields := strings.Split(strings.TrimSpace(s), ".")
	if len(fields) < 3 || len(fields) > 4 {
		return v, false
	}
	for i, f := range fields {
		n, err := strconv.ParseUint(f, 10, 32)
		if err != nil {
			return v, false
		}
		v[i] = uint32(n)
	}
	return v, true
}

// compareBuild compares major.minor.build only, because Windows Installer
// ignores the fourth field when it decides whether a newer version is present.
func compareBuild(a, b version) int {
	for i := range 3 {
		if a[i] != b[i] {
			if a[i] < b[i] {
				return -1
			}
			return 1
		}
	}
	return 0
}

// detectWith reports whether a registered product under the MSI's upgrade code
// is at least the MSI's own version. The MSI is the pinned package, so a pin
// bump needs no code change here. The rule matches the package's own early
// exit: when this holds, msiexec would change nothing.
func detectWith(msi string, api installerAPI) (GameInputStatus, error) {
	upgradeCode, productVersion, err := api.readMSI(msi)
	if err != nil {
		return GameInputStatus{}, err
	}
	if upgradeCode == "" {
		return GameInputStatus{}, fmt.Errorf("%s has no UpgradeCode property", msi)
	}
	required, ok := parseVersion(productVersion)
	if !ok {
		return GameInputStatus{}, fmt.Errorf("%s has an unusable ProductVersion %q", msi, productVersion)
	}
	products, err := api.related(upgradeCode)
	if err != nil {
		return GameInputStatus{}, err
	}
	var best version
	var status GameInputStatus
	for _, pc := range products {
		if api.state(pc) != installedState {
			continue
		}
		s, err := api.version(pc)
		if err != nil {
			continue
		}
		v, ok := parseVersion(s)
		if !ok || compareBuild(v, required) < 0 {
			continue
		}
		if !status.Installed || v.after(best) {
			best, status = v, GameInputStatus{Installed: true, Version: strings.TrimSpace(s)}
		}
	}
	return status, nil
}

// after orders by all four fields, so Version names the newest of several
// products that agree on the first three.
func (v version) after(o version) bool {
	for i := range v {
		if v[i] != o[i] {
			return v[i] > o[i]
		}
	}
	return false
}

// exitCodeResult maps a msiexec exit code to the result of InstallGameInput.
func exitCodeResult(code uint32) (rebootNeeded bool, err error) {
	switch code {
	case 0:
		return false, nil
	case exitRebootNeeded:
		return true, nil
	case exitCancelled, exitUserExit:
		return false, fmt.Errorf("%w (exit code %d)", ErrDeclined, code)
	case exitAlreadyActive:
		return false, fmt.Errorf("another installation is in progress (exit code %d)", code)
	default:
		return false, fmt.Errorf("msiexec exited with code %d", code)
	}
}

// installWith runs the installer through run, which starts msiexec with the
// given parameters elevated and returns its exit code. Keeping /passive matters:
// with full UI, "a newer version is installed" becomes an error instead of an
// exit with code 0.
func installWith(msi string, run func(params string) (uint32, error)) (rebootNeeded bool, err error) {
	code, err := run(fmt.Sprintf(`/i "%s" /passive /norestart`, msi))
	if err != nil {
		if errors.Is(err, syscall.Errno(exitCancelled)) {
			return false, fmt.Errorf("%w: %v", ErrDeclined, err)
		}
		return false, err
	}
	return exitCodeResult(code)
}
