package main

import (
	"golang.org/x/sys/windows"

	"tox2-recomp/tools/launcher/internal/toolchain"
)

// platformSupported reports whether the launcher can build on this system.
func platformSupported() error { return nil }

// bindPlatform sets the steps whose code exists only in Windows files.
func bindPlatform(s *steps) {
	s.detectVS = toolchain.DetectVS
	s.provisionXwin = toolchain.ProvisionXwin
	s.provisionVulkan = toolchain.ProvisionVulkan
	s.xwinLicenseURL = toolchain.XwinLicenseURL
	s.elevated = func() bool { return windows.GetCurrentProcessToken().IsElevated() }
	s.shortcut = makeShortcut
	s.startGame = startGame
}
