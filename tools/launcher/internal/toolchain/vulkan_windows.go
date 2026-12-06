package toolchain

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strings"

	"github.com/bodgit/sevenzip"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// vulkanFiles lists, per embedded archive, the members that the build reads:
// cmake/Render.cmake wants shaderc_combined.lib and shaderc.hpp, and shaderc.hpp
// includes the other four headers. archive is the archive's name after the
// version; members are slash-separated paths.
var vulkanFiles = []struct {
	archive string
	members []string
}{
	{"Lib.7z", []string{"Lib/shaderc_combined.lib"}},
	{"Include.7z", []string{
		"Include/shaderc/shaderc.hpp", "Include/shaderc/shaderc.h", "Include/shaderc/env.h",
		"Include/shaderc/status.h", "Include/shaderc/visibility.h",
	}},
}

// vulkanCoreComponent is the directory of the SDK installer's core component in
// the names of the embedded archives.
const vulkanCoreComponent = "com.lunarg.vulkan.core/"

// ProvisionVulkan makes the shaderc library and headers available to the build
// without running the SDK installer. It downloads the pinned installer, reads the
// core component's Lib.7z and Include.7z in place at their pinned offsets, checks
// their SHA-256, and writes the six files that the build reads into <work>/vulkan.
// It returns that directory, the value of VULKAN_SDK for the child processes.
//
// A directory whose marker names the pinned installer and that holds the six
// files is used again without a request.
func ProvisionVulkan(ctx context.Context, d workdir.Dir, pin pins.Tool, p ui.Progress) (sdkRoot string, err error) {
	sdkRoot = d.Vulkan()
	archives := make([]pins.Embedded, len(vulkanFiles))
	for i, vf := range vulkanFiles {
		name := vulkanCoreComponent + pin.Version + vf.archive
		j := slices.IndexFunc(pin.Embedded, func(e pins.Embedded) bool { return e.Name == name })
		if j < 0 {
			return "", fmt.Errorf("tool pin %s: no embedded archive %q", pin.Name, name)
		}
		archives[i] = pin.Embedded[j]
	}
	file, err := archiveName(pin)
	if err != nil {
		return "", err
	}

	var wanted []string
	for _, vf := range vulkanFiles {
		for _, m := range vf.members {
			wanted = append(wanted, filepath.Join(sdkRoot, filepath.FromSlash(m)))
		}
	}
	if fetch.MarkerMatches(sdkRoot, pin.SHA256) && allRegular(wanted) {
		return sdkRoot, nil
	}

	p.Step("Downloading the Vulkan SDK installer")
	defer p.Done()
	exePath := filepath.Join(d.Downloads(), file)
	if err := fetch.Download(ctx, pin.URL, exePath, fetch.Pin{SHA256: pin.SHA256, Size: pin.Size}, p); err != nil {
		return "", fmt.Errorf("download %s: %w", pin.Name, err)
	}
	exe, err := os.Open(exePath)
	if err != nil {
		return "", err
	}
	defer exe.Close()
	info, err := exe.Stat()
	if err != nil {
		return "", err
	}

	// Both archives are checked before either is read: a wrong offset or a changed
	// installer layout must stop here, not inside the 7z decoder.
	p.Done()
	p.Step("Checking the archives inside the installer")
	sections := make([]*io.SectionReader, len(archives))
	for i, a := range archives {
		if a.Offset < 0 || a.Size <= 0 || a.Offset > info.Size()-a.Size {
			return "", fmt.Errorf("%s: the pinned range %d+%d lies outside the %d bytes of the installer",
				a.Name, a.Offset, a.Size, info.Size())
		}
		sections[i] = io.NewSectionReader(exe, a.Offset, a.Size)
		h := sha256.New()
		if _, err := io.Copy(h, sections[i]); err != nil {
			return "", fmt.Errorf("read %s: %w", a.Name, err)
		}
		if got := hex.EncodeToString(h.Sum(nil)); got != a.SHA256 {
			return "", fmt.Errorf("%s inside the installer has SHA-256 %s, the pin says %s", a.Name, got, a.SHA256)
		}
		if err := ctx.Err(); err != nil {
			return "", err
		}
	}

	// The files are written to a staging directory that replaces <work>/vulkan at
	// the end, so the directory never holds a partial set.
	staging := fmt.Sprintf("%s.staging-%d", sdkRoot, os.Getpid())
	if err := os.RemoveAll(staging); err != nil {
		return "", err
	}
	if err := os.MkdirAll(staging, 0o755); err != nil {
		return "", err
	}
	defer func() {
		if err != nil {
			os.RemoveAll(staging)
		}
	}()
	root, err := os.OpenRoot(staging)
	if err != nil {
		return "", err
	}
	defer root.Close()

	p.Done()
	p.Step("Unpacking the shaderc library and headers")
	for i, vf := range vulkanFiles {
		if err := extractSevenZip(sections[i], archives[i].Size, vf.members, root); err != nil {
			return "", fmt.Errorf("unpack %s: %w", archives[i].Name, err)
		}
	}
	// The marker goes into the staging directory, so it appears together with
	// the files.
	if err := fetch.WriteMarker(staging, pin.SHA256); err != nil {
		return "", err
	}
	// Windows cannot rename a directory that has an open handle.
	if err := root.Close(); err != nil {
		return "", err
	}
	if err := replaceDir(staging, sdkRoot); err != nil {
		return "", err
	}
	return sdkRoot, nil
}

// replaceDir renames dir to dest, replacing an existing dest, which is restored
// if the rename fails.
func replaceDir(dir, dest string) error {
	old := fmt.Sprintf("%s.old-%d", dest, os.Getpid())
	if err := os.RemoveAll(old); err != nil {
		return err
	}
	hadOld := true
	if err := os.Rename(dest, old); errors.Is(err, fs.ErrNotExist) {
		hadOld = false
	} else if err != nil {
		return err
	}
	if err := os.Rename(dir, dest); err != nil {
		if hadOld {
			os.Rename(old, dest)
		}
		return err
	}
	return os.RemoveAll(old)
}

// extractSevenZip writes the wanted members of the 7z archive in r below root,
// keeping their relative paths. Every member name of the archive is checked, not
// only the wanted ones: an archive that holds an unsafe name is refused whole.
// Each wanted member must occur exactly once as a regular file.
func extractSevenZip(r io.ReaderAt, size int64, wanted []string, root *os.Root) error {
	zr, err := sevenzip.NewReader(r, size)
	if err != nil {
		return err
	}
	names := make([]string, len(zr.File))
	for i, f := range zr.File {
		if names[i], err = cleanMemberName(f.Name); err != nil {
			return err
		}
	}
	written := map[string]bool{}
	// The archive is one solid block, so the members are read in archive order.
	for i, f := range zr.File {
		if !slices.Contains(wanted, names[i]) {
			continue
		}
		if written[names[i]] {
			return fmt.Errorf("member %q occurs twice", names[i])
		}
		if f.FileInfo().IsDir() || !f.FileInfo().Mode().IsRegular() {
			return fmt.Errorf("member %q is not a regular file", names[i])
		}
		if err := writeSevenZipMember(f, root, names[i]); err != nil {
			return fmt.Errorf("member %q: %w", names[i], err)
		}
		written[names[i]] = true
	}
	for _, w := range wanted {
		if !written[w] {
			return fmt.Errorf("member %q is missing", w)
		}
	}
	return nil
}

func writeSevenZipMember(f *sevenzip.File, root *os.Root, rel string) error {
	in, err := f.Open()
	if err != nil {
		return err
	}
	defer in.Close()
	local := filepath.FromSlash(rel)
	if err := root.MkdirAll(filepath.Dir(local), 0o755); err != nil {
		return err
	}
	// O_EXCL: a name that was already written is a malformed archive.
	out, err := root.OpenFile(local, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
	if err != nil {
		return err
	}
	// Reading to the end makes the reader check the member's CRC.
	n, err := io.Copy(out, in)
	if err != nil {
		out.Close()
		return err
	}
	if n != int64(f.UncompressedSize) {
		out.Close()
		return fmt.Errorf("read %d bytes, the archive lists %d", n, f.UncompressedSize)
	}
	return out.Close()
}

// cleanMemberName turns a 7z member name into a slash-separated relative path.
// 7z archives made on Windows use backslashes. Names that are absolute, hold a
// ".." element, a colon (drive letters, alternate data streams) or a NUL byte
// are refused.
func cleanMemberName(name string) (string, error) {
	n := strings.ReplaceAll(name, `\`, "/")
	if strings.ContainsAny(n, ":\x00") {
		return "", fmt.Errorf("member name %q contains a colon or NUL", name)
	}
	if strings.HasPrefix(n, "/") {
		return "", fmt.Errorf("member name %q is absolute", name)
	}
	var parts []string
	for _, el := range strings.Split(n, "/") {
		switch el {
		case "", ".":
		case "..":
			return "", fmt.Errorf("member name %q contains \"..\"", name)
		default:
			parts = append(parts, el)
		}
	}
	return strings.Join(parts, "/"), nil
}
