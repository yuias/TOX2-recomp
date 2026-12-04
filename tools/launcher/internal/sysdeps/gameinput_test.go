package sysdeps

import (
	"errors"
	"strings"
	"syscall"
	"testing"
)

const (
	testUpgradeCode = "{37042BD3-CED5-451B-818A-3E9454BDF060}"
	testPinned      = "3.5.283.0"
)

// product is one fake registration under the upgrade code.
type product struct {
	code, version string
	state         int
}

// fakeAPI returns an installerAPI that reads the pinned package properties
// from the arguments and lists the given registrations.
func fakeAPI(pinned string, products ...product) installerAPI {
	byCode := map[string]product{}
	var codes []string
	for _, p := range products {
		byCode[p.code] = p
		codes = append(codes, p.code)
	}
	return installerAPI{
		readMSI: func(string) (string, string, error) { return testUpgradeCode, pinned, nil },
		related: func(uc string) ([]string, error) {
			if uc != testUpgradeCode {
				return nil, errors.New("queried an upgrade code other than the MSI's")
			}
			return codes, nil
		},
		state:   func(pc string) int { return byCode[pc].state },
		version: func(pc string) (string, error) { return byCode[pc].version, nil },
	}
}

func detect(t *testing.T, api installerAPI) GameInputStatus {
	t.Helper()
	got, err := detectWith("pinned.msi", api)
	if err != nil {
		t.Fatal(err)
	}
	return got
}

func TestDetectionInstalledNewer(t *testing.T) {
	got := detect(t, fakeAPI(testPinned,
		product{"{A}", "3.5.283.0", installedState},
		product{"{B}", "4.1.315.0", installedState},
	))
	if want := (GameInputStatus{Installed: true, Version: "4.1.315.0"}); got != want {
		t.Errorf("got %+v, want %+v", got, want)
	}
}

func TestDetectionInstalledOlder(t *testing.T) {
	got := detect(t, fakeAPI(testPinned, product{"{A}", "3.5.282.9", installedState}))
	if got.Installed || got.Version != "" {
		t.Errorf("an older runtime must count as missing, got %+v", got)
	}
	// A newer version that is advertised only, or broken, does not count.
	got = detect(t, fakeAPI(testPinned,
		product{"{A}", "4.1.315.0", 1},
		product{"{B}", "4.1.315.0", -6},
	))
	if got.Installed {
		t.Errorf("a product whose state is not 5 must count as missing, got %+v", got)
	}
}

func TestDetectionMissing(t *testing.T) {
	if got := detect(t, fakeAPI(testPinned)); got.Installed || got.Version != "" {
		t.Errorf("got %+v, want not installed", got)
	}
}

func TestDetectionComparesThreeFields(t *testing.T) {
	// The fourth field is ignored: 3.5.283.0 satisfies a pin of 3.5.283.5.
	got := detect(t, fakeAPI("3.5.283.5", product{"{A}", "3.5.283.0", installedState}))
	if !got.Installed || got.Version != "3.5.283.0" {
		t.Errorf("got %+v, want installed 3.5.283.0", got)
	}
	// The third field is not.
	got = detect(t, fakeAPI("3.5.284.0", product{"{A}", "3.5.283.9", installedState}))
	if got.Installed {
		t.Errorf("3.5.283.9 must not satisfy 3.5.284.0, got %+v", got)
	}
	// Fields compare as integers, not as text.
	got = detect(t, fakeAPI("3.5.283.0", product{"{A}", "3.10.0.0", installedState}))
	if !got.Installed {
		t.Errorf("3.10.0.0 is newer than 3.5.283.0, got %+v", got)
	}
	// Equal on three fields: the higher fourth field names the version.
	got = detect(t, fakeAPI(testPinned,
		product{"{A}", "3.5.283.1", installedState},
		product{"{B}", "3.5.283.7", installedState},
		product{"{C}", "3.5.283.3", installedState},
	))
	if got.Version != "3.5.283.7" {
		t.Errorf("got version %q, want 3.5.283.7", got.Version)
	}
	// An unparsable version counts as missing.
	for _, bad := range []string{"", "abc", "4.1", "4.1.x.0", "4.1.315.0.1", "-4.1.315.0", "4.1.315.99999999999"} {
		got := detect(t, fakeAPI(testPinned, product{"{A}", bad, installedState}))
		if got.Installed {
			t.Errorf("version %q must count as missing, got %+v", bad, got)
		}
	}
}

func TestDetectionRejectsBadPackage(t *testing.T) {
	api := fakeAPI(testPinned)
	api.readMSI = func(string) (string, string, error) { return testUpgradeCode, "not a version", nil }
	if _, err := detectWith("pinned.msi", api); err == nil {
		t.Error("an unparsable pinned ProductVersion must be an error")
	}
	api.readMSI = func(string) (string, string, error) { return "", testPinned, nil }
	if _, err := detectWith("pinned.msi", api); err == nil {
		t.Error("a missing UpgradeCode must be an error")
	}
	want := errors.New("cannot open")
	api.readMSI = func(string) (string, string, error) { return "", "", want }
	if _, err := detectWith("pinned.msi", api); !errors.Is(err, want) {
		t.Errorf("got %v, want the reader error", err)
	}
}

func TestExitCodeMapping(t *testing.T) {
	tests := []struct {
		code     uint32
		reboot   bool
		declined bool
		failed   bool
	}{
		{code: 0},
		{code: 3010, reboot: true},
		{code: 1223, declined: true},
		{code: 1602, declined: true},
		{code: 1618, failed: true},
		{code: 1638, failed: true},
		{code: 1603, failed: true},
	}
	for _, tc := range tests {
		reboot, err := exitCodeResult(tc.code)
		if reboot != tc.reboot {
			t.Errorf("code %d: reboot = %v, want %v", tc.code, reboot, tc.reboot)
		}
		if got := errors.Is(err, ErrDeclined); got != tc.declined {
			t.Errorf("code %d: declined = %v, want %v (err %v)", tc.code, got, tc.declined, err)
		}
		if got := err != nil && !errors.Is(err, ErrDeclined); got != tc.failed {
			t.Errorf("code %d: failed = %v, want %v (err %v)", tc.code, got, tc.failed, err)
		}
	}
}

func TestInstallRunsPassiveMSI(t *testing.T) {
	var params string
	reboot, err := installWith(`pkg dir\GameInputRedist.msi`, func(p string) (uint32, error) {
		params = p
		return 3010, nil
	})
	if err != nil || !reboot {
		t.Errorf("got reboot=%v err=%v, want reboot and no error", reboot, err)
	}
	want := `/i "pkg dir\GameInputRedist.msi" /passive /norestart`
	if params != want {
		t.Errorf("params = %q, want %q", params, want)
	}
}

func TestInstallDeclinedUAC(t *testing.T) {
	// ShellExecuteEx reports a declined UAC prompt as ERROR_CANCELLED.
	_, err := installWith("x.msi", func(string) (uint32, error) {
		return 0, errors.Join(errors.New("start msiexec"), syscall.Errno(1223))
	})
	if !errors.Is(err, ErrDeclined) {
		t.Errorf("got %v, want ErrDeclined", err)
	}
	// Any other start failure is a plain error.
	_, err = installWith("x.msi", func(string) (uint32, error) { return 0, errors.New("no such file") })
	if err == nil || errors.Is(err, ErrDeclined) || !strings.Contains(err.Error(), "no such file") {
		t.Errorf("got %v, want the start error", err)
	}
}
