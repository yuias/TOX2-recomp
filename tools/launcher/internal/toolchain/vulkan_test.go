//go:build windows

package toolchain

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"hash/crc32"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"unicode/utf16"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/pins"
)

type sevenZipMember struct {
	name string
	data string
}

// sevenZipNumber encodes n in the variable-length number format of 7z headers:
// the leading one bits of the first byte count the bytes that follow.
func sevenZipNumber(n uint64) []byte {
	for extra := 0; extra <= 8; extra++ {
		if extra < 8 && n >= 1<<(7*(extra+1)) {
			continue
		}
		first := byte(0xFF<<(8-extra)) | byte(n>>(8*extra))
		if extra == 8 {
			first = 0xFF
		}
		out := []byte{first}
		for i := range extra {
			out = append(out, byte(n>>(8*i)))
		}
		return out
	}
	panic("unreachable")
}

// buildSevenZip makes a 7z archive that stores the members uncompressed (the
// Copy method) in one solid block, with a plain header and a CRC per member.
// Member data must not be empty.
func buildSevenZip(members []sevenZipMember) []byte {
	var packed bytes.Buffer
	for _, m := range members {
		packed.WriteString(m.data)
	}
	num := func(n int) []byte { return sevenZipNumber(uint64(n)) }

	var h bytes.Buffer
	h.WriteByte(0x01) // Header
	h.WriteByte(0x04) // MainStreamsInfo
	h.WriteByte(0x06) // PackInfo
	h.Write(num(0))   // pack position
	h.Write(num(1))   // pack streams
	h.WriteByte(0x09) // sizes
	h.Write(num(packed.Len()))
	h.WriteByte(0x00)
	h.WriteByte(0x07) // UnpackInfo
	h.WriteByte(0x0B) // Folder
	h.Write(num(1))   // folders
	h.WriteByte(0x00) // not external
	h.Write(num(1))   // coders
	h.Write([]byte{0x01, 0x00})
	h.WriteByte(0x0C) // coder unpack sizes
	h.Write(num(packed.Len()))
	h.WriteByte(0x00)
	h.WriteByte(0x08) // SubStreamsInfo
	h.WriteByte(0x0D)
	h.Write(num(len(members)))
	if len(members) > 1 {
		h.WriteByte(0x09)
		for _, m := range members[:len(members)-1] {
			h.Write(num(len(m.data)))
		}
	}
	h.WriteByte(0x0A) // CRCs
	h.WriteByte(0x01) // all defined
	for _, m := range members {
		h.Write(binary.LittleEndian.AppendUint32(nil, crc32.ChecksumIEEE([]byte(m.data))))
	}
	h.WriteByte(0x00)
	h.WriteByte(0x00) // end of MainStreamsInfo
	h.WriteByte(0x05) // FilesInfo
	h.Write(num(len(members)))
	var names bytes.Buffer
	names.WriteByte(0x00) // not external
	for _, m := range members {
		for _, u := range utf16.Encode([]rune(m.name)) {
			names.Write(binary.LittleEndian.AppendUint16(nil, u))
		}
		names.Write([]byte{0, 0})
	}
	h.WriteByte(0x11) // names
	h.Write(num(names.Len()))
	h.Write(names.Bytes())
	h.WriteByte(0x00) // end of FilesInfo
	h.WriteByte(0x00) // end of Header

	start := binary.LittleEndian.AppendUint64(nil, uint64(packed.Len()))
	start = binary.LittleEndian.AppendUint64(start, uint64(h.Len()))
	start = binary.LittleEndian.AppendUint32(start, crc32.ChecksumIEEE(h.Bytes()))
	var out bytes.Buffer
	out.Write([]byte{'7', 'z', 0xBC, 0xAF, 0x27, 0x1C, 0, 4})
	out.Write(binary.LittleEndian.AppendUint32(nil, crc32.ChecksumIEEE(start)))
	out.Write(start)
	out.Write(packed.Bytes())
	out.Write(h.Bytes())
	return out.Bytes()
}

// vulkanFixture is a stand-in for the SDK installer: junk bytes with the two
// archives at known offsets, and the pin that describes it.
type vulkanFixture struct {
	pin pins.Tool
	exe []byte
}

func sha256Hex(b []byte) string {
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}

const fixtureVersion = "9.9.9.9"

func newVulkanFixture(t *testing.T, lib, include []sevenZipMember) vulkanFixture {
	t.Helper()
	libZ, includeZ := buildSevenZip(lib), buildSevenZip(include)
	var exe bytes.Buffer
	exe.WriteString("MZ installer prefix ")
	includeOff := exe.Len()
	exe.Write(includeZ)
	exe.WriteString(" metadata between the archives ")
	libOff := exe.Len()
	exe.Write(libZ)
	exe.WriteString(" trailer")
	pin := pins.Tool{
		Name: "vulkan-sdk", Version: fixtureVersion, Format: "file",
		URL:    "https://downloads.invalid/sdk/vulkansdk-fixture.exe",
		SHA256: sha256Hex(exe.Bytes()), Size: int64(exe.Len()),
		Embedded: []pins.Embedded{
			{Name: "com.lunarg.vulkan.core/" + fixtureVersion + "Lib.7z", Offset: int64(libOff), Size: int64(len(libZ)), SHA256: sha256Hex(libZ)},
			{Name: "com.lunarg.vulkan.core/" + fixtureVersion + "Include.7z", Offset: int64(includeOff), Size: int64(len(includeZ)), SHA256: sha256Hex(includeZ)},
		},
	}
	return vulkanFixture{pin, exe.Bytes()}
}

// seedExe stores the fixture installer as the finished download, so that no
// request is made.
func (f vulkanFixture) seedExe(t *testing.T, downloads string) string {
	t.Helper()
	if err := os.MkdirAll(downloads, 0o777); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(downloads, "vulkansdk-fixture.exe")
	if err := os.WriteFile(path, f.exe, 0o666); err != nil {
		t.Fatal(err)
	}
	return path
}

// goodMembers are the members of a valid fixture. Backslashes are the separator
// of archives made on Windows. The unwanted members must not be extracted.
func goodMembers() (lib, include []sevenZipMember) {
	lib = []sevenZipMember{
		{`Lib\shaderc.lib`, "unwanted static library"},
		{`Lib\shaderc_combined.lib`, "combined library bytes"},
		{`Lib\shaderc_shared.lib`, "unwanted import library"},
	}
	include = []sevenZipMember{
		{`Include\vulkan\vulkan.h`, "unwanted vulkan header"},
		{`Include\shaderc\shaderc.hpp`, "hpp"},
		{`Include\shaderc\shaderc.h`, "h"},
		{`Include\shaderc\env.h`, "env"},
		{`Include\shaderc\status.h`, "status"},
		{`Include\shaderc\visibility.h`, "visibility"},
	}
	return lib, include
}

func listFiles(t *testing.T, dir string) []string {
	t.Helper()
	var files []string
	err := filepath.WalkDir(dir, func(path string, e os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if !e.IsDir() {
			rel, err := filepath.Rel(dir, path)
			if err != nil {
				return err
			}
			files = append(files, filepath.ToSlash(rel))
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	slices.Sort(files)
	return files
}

func TestBuildSevenZipRoundTrip(t *testing.T) {
	// The fixture builder is itself test code; check it with the reader under
	// test before it is trusted to produce the failing cases.
	lib, _ := goodMembers()
	data := buildSevenZip(lib)
	dir := t.TempDir()
	root, err := os.OpenRoot(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer root.Close()
	if err := extractSevenZip(bytes.NewReader(data), int64(len(data)), []string{"Lib/shaderc_combined.lib"}, root); err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(filepath.Join(dir, "Lib", "shaderc_combined.lib"))
	if err != nil || string(got) != "combined library bytes" {
		t.Fatalf("read back %q, %v", got, err)
	}
}

func TestProvisionVulkanExtractsSixFiles(t *testing.T) {
	d := testDir(t)
	lib, include := goodMembers()
	fx := newVulkanFixture(t, lib, include)
	exe := fx.seedExe(t, d.Downloads())

	p := &recordProgress{}
	sdk, err := ProvisionVulkan(context.Background(), d, fx.pin, p)
	if err != nil {
		t.Fatal(err)
	}
	if sdk != d.Vulkan() {
		t.Errorf("sdk root = %q, want %q", sdk, d.Vulkan())
	}
	want := []string{
		".verified-sha256", "Include/shaderc/env.h", "Include/shaderc/shaderc.h", "Include/shaderc/shaderc.hpp",
		"Include/shaderc/status.h", "Include/shaderc/visibility.h", "Lib/shaderc_combined.lib",
	}
	if got := listFiles(t, sdk); !slices.Equal(got, want) {
		t.Errorf("files = %v, want %v", got, want)
	}
	if b, _ := os.ReadFile(filepath.Join(sdk, "Lib", "shaderc_combined.lib")); string(b) != "combined library bytes" {
		t.Errorf("shaderc_combined.lib = %q", b)
	}
	if b, _ := os.ReadFile(filepath.Join(sdk, "Include", "shaderc", "env.h")); string(b) != "env" {
		t.Errorf("env.h = %q", b)
	}
	if !fetch.MarkerMatches(sdk, fx.pin.SHA256) {
		t.Error("the marker does not hold the installer hash")
	}
	// Download, check and unpack each close their own step.
	if p.dones != 3 {
		t.Errorf("progress ended %d times, want 3", p.dones)
	}
	if leftovers, _ := filepath.Glob(d.Vulkan() + ".*"); len(leftovers) != 0 {
		t.Errorf("staging leftovers: %v", leftovers)
	}

	// With the marker and the files in place nothing is read or fetched, even
	// when the download is gone.
	if err := os.Remove(exe); err != nil {
		t.Fatal(err)
	}
	if _, err := ProvisionVulkan(context.Background(), d, fx.pin, &recordProgress{}); err != nil {
		t.Fatalf("second run: %v", err)
	}

	// A missing file brings the extraction back. The installer is put back first,
	// because the invalid host cannot serve a download.
	if err := os.Remove(filepath.Join(sdk, "Include", "shaderc", "env.h")); err != nil {
		t.Fatal(err)
	}
	fx.seedExe(t, d.Downloads())
	if _, err := ProvisionVulkan(context.Background(), d, fx.pin, &recordProgress{}); err != nil {
		t.Fatalf("repair run: %v", err)
	}
	if b, _ := os.ReadFile(filepath.Join(sdk, "Include", "shaderc", "env.h")); string(b) != "env" {
		t.Errorf("env.h after repair = %q", b)
	}
}

func TestExtractRejectsUnsafeNames(t *testing.T) {
	// The drive-letter names are assembled so that no literal path with a drive
	// letter appears in the source.
	drive := "q" + ":"
	unsafe := []string{
		`..\x`, `../x`, `Lib\..\..\x`, `/abs/x`, `\abs\x`, drive + `\x`, drive + `/x`, `Lib\shaderc_combined.lib:stream`,
	}
	for _, name := range unsafe {
		t.Run(name, func(t *testing.T) {
			d := testDir(t)
			lib, include := goodMembers()
			// The unsafe member is not one of the wanted files: the whole archive
			// is refused all the same.
			lib = append(lib, sevenZipMember{name, "payload"})
			fx := newVulkanFixture(t, lib, include)
			fx.seedExe(t, d.Downloads())

			_, err := ProvisionVulkan(context.Background(), d, fx.pin, &recordProgress{})
			if err == nil {
				t.Fatal("an archive with an unsafe member name was accepted")
			}
			if _, statErr := os.Stat(d.Vulkan()); statErr == nil {
				t.Error("the vulkan directory exists after a refused archive")
			}
			// The names above would land here if they were joined to a directory
			// next to the work directory.
			for _, escaped := range []string{filepath.Join(d.Root, "x"), filepath.Join(filepath.Dir(d.Root), "x")} {
				if _, statErr := os.Stat(escaped); statErr == nil {
					t.Errorf("%s was written", escaped)
				}
			}
			if leftovers, _ := filepath.Glob(d.Vulkan() + ".*"); len(leftovers) != 0 {
				t.Errorf("staging leftovers: %v", leftovers)
			}
		})
	}
}

func TestArchiveHashMismatch(t *testing.T) {
	for _, which := range []int{0, 1} {
		d := testDir(t)
		lib, include := goodMembers()
		// The Lib archive could not be extracted (its wanted member is missing), so
		// a hash error shows that the check ran before any extraction.
		fx := newVulkanFixture(t, lib[:1], include)
		fx.seedExe(t, d.Downloads())
		fx.pin.Embedded = slices.Clone(fx.pin.Embedded)
		fx.pin.Embedded[which].SHA256 = strings.Repeat("0", 64)

		_, err := ProvisionVulkan(context.Background(), d, fx.pin, &recordProgress{})
		if err == nil || !strings.Contains(err.Error(), fx.pin.Embedded[which].Name+" inside the installer has SHA-256") {
			t.Errorf("embedded %d: err = %v, want a SHA-256 mismatch naming the archive", which, err)
		}
		if _, statErr := os.Stat(d.Vulkan()); statErr == nil {
			t.Errorf("embedded %d: the vulkan directory exists", which)
		}
		if leftovers, _ := filepath.Glob(d.Vulkan() + ".*"); len(leftovers) != 0 {
			t.Errorf("embedded %d: staging leftovers: %v", which, leftovers)
		}
	}
}

func TestVulkanPinErrors(t *testing.T) {
	lib, include := goodMembers()
	t.Run("range outside the installer", func(t *testing.T) {
		d := testDir(t)
		fx := newVulkanFixture(t, lib, include)
		fx.seedExe(t, d.Downloads())
		fx.pin.Embedded = slices.Clone(fx.pin.Embedded)
		fx.pin.Embedded[0].Offset = fx.pin.Size
		if _, err := ProvisionVulkan(context.Background(), d, fx.pin, &recordProgress{}); err == nil {
			t.Error("a range past the end of the installer was accepted")
		}
	})
	t.Run("missing archive pin", func(t *testing.T) {
		d := testDir(t)
		fx := newVulkanFixture(t, lib, include)
		fx.pin.Embedded = fx.pin.Embedded[:1]
		if _, err := ProvisionVulkan(context.Background(), d, fx.pin, &recordProgress{}); err == nil {
			t.Error("a pin without the Include archive was accepted")
		}
	})
	t.Run("missing wanted member", func(t *testing.T) {
		d := testDir(t)
		fx := newVulkanFixture(t, lib[:1], include)
		fx.seedExe(t, d.Downloads())
		_, err := ProvisionVulkan(context.Background(), d, fx.pin, &recordProgress{})
		if err == nil || !strings.Contains(err.Error(), "shaderc_combined.lib") {
			t.Errorf("err = %v, want the missing library named", err)
		}
		if _, statErr := os.Stat(d.Vulkan()); statErr == nil {
			t.Error("the vulkan directory exists after a failed extraction")
		}
	})
	t.Run("duplicate wanted member", func(t *testing.T) {
		d := testDir(t)
		dup := append(slices.Clone(lib), lib[1])
		fx := newVulkanFixture(t, dup, include)
		fx.seedExe(t, d.Downloads())
		if _, err := ProvisionVulkan(context.Background(), d, fx.pin, &recordProgress{}); err == nil {
			t.Error("an archive with a repeated wanted member was accepted")
		}
	})
}

// TestVulkanPinMatchesArchiveNames guards the link between the committed pin and
// the names ProvisionVulkan derives from its version.
func TestVulkanPinMatchesArchiveNames(t *testing.T) {
	tools, err := pins.Tools()
	if err != nil {
		t.Fatal(err)
	}
	pin, err := pins.Find(tools, "vulkan-sdk")
	if err != nil {
		t.Fatal(err)
	}
	for _, vf := range vulkanFiles {
		name := vulkanCoreComponent + pin.Version + vf.archive
		if !slices.ContainsFunc(pin.Embedded, func(e pins.Embedded) bool { return e.Name == name }) {
			t.Errorf("the pin has no embedded archive %q", name)
		}
	}
	if len(pin.Embedded) != len(vulkanFiles) {
		t.Errorf("the pin has %d embedded archives, want %d", len(pin.Embedded), len(vulkanFiles))
	}
	if file, err := archiveName(pin); err != nil || file != "vulkansdk-windows-X64-"+pin.Version+".exe" {
		t.Errorf("archiveName = %q, %v", file, err)
	}
}
