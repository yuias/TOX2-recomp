package toolchain

import (
	"archive/zip"
	"bytes"
	"context"
	"crypto/sha256"
	_ "embed"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"regexp"
	"strings"
	"text/template"

	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

const (
	// xwinCRTVersion and xwinSDKVersion select the packages inside the pinned
	// channel manifest. The manifest already lists a newer CRT, and the redist
	// package and the -fms-compatibility-version below belong to 14.52.
	xwinCRTVersion = "14.52"
	xwinSDKVersion = "10.0.28000"

	// XwinLicenseURL is the licence that xwin asks the player to accept. The
	// caller shows it before ProvisionXwin runs.
	XwinLicenseURL = "https://go.microsoft.com/fwlink/?LinkId=2086102"

	// xwinLogTailLines is the number of output lines in the error of a failed
	// xwin run.
	xwinLogTailLines = 40
)

//go:embed toolchain.cmake.tmpl
var toolchainTemplate string

// ProvisionXwin makes the Microsoft C++ headers, libraries and Windows SDK
// available without Visual Studio: it splats the packages of the pinned channel
// manifest into <work>/msvc, writes <work>/msvc/toolchain.cmake, and extracts the
// C++ runtime DLLs from the pinned redistributable package into <work>/msvc/crt.
// The caller has asked for the licence consent before.
//
// A splat that was completed for the same pins is used again without a request.
func ProvisionXwin(ctx context.Context, d workdir.Dir, tools []pins.Tool, p ui.Progress) (*MSVC, error) {
	xwin, err := pins.Find(tools, "xwin")
	if err != nil {
		return nil, err
	}
	chman, err := pins.Find(tools, "vs-channel-manifest")
	if err != nil {
		return nil, err
	}
	redist, err := pins.Find(tools, "vc-crt-redist")
	if err != nil {
		return nil, err
	}
	chmanFile, err := archiveName(chman)
	if err != nil {
		return nil, err
	}
	redistFile, err := archiveName(redist)
	if err != nil {
		return nil, err
	}

	msvcDir := d.Msvc()
	crtDir := filepath.Join(msvcDir, "crt")
	toolchainFile := filepath.Join(msvcDir, "toolchain.cmake")
	crtDLLs := make([]string, len(crtDLLNames))
	for i, name := range crtDLLNames {
		crtDLLs[i] = filepath.Join(crtDir, name)
	}
	result := &MSVC{
		Kind:      "xwin",
		CMakeArgs: []string{"-DCMAKE_TOOLCHAIN_FILE=" + filepath.ToSlash(toolchainFile)},
		CRTDLLs:   crtDLLs,
	}

	// A root that cannot be written into the toolchain file must fail before the
	// downloads and the splat, not after them.
	toolchainText, err := renderToolchain(filepath.ToSlash(msvcDir), xwinCRTVersion)
	if err != nil {
		return nil, err
	}
	marker := xwinMarker(xwin, chman, redist)
	if fetch.MarkerMatches(msvcDir, marker) && allRegular(append([]string{toolchainFile}, crtDLLs...)) {
		return result, nil
	}

	// Everything that can be refused is fetched and checked before the long
	// splat starts.
	if err := Provision(ctx, d, tools, []string{"xwin"}, p); err != nil {
		return nil, err
	}
	p.Step("Downloading the Visual Studio channel manifest and the C++ runtime package")
	defer p.Done()
	chmanPath := filepath.Join(d.Downloads(), chmanFile)
	if err := fetch.Download(ctx, chman.URL, chmanPath, fetch.Pin{SHA256: chman.SHA256, Size: chman.Size}, p); err != nil {
		return nil, fmt.Errorf("download %s: %w", chman.Name, err)
	}
	redistPath := filepath.Join(d.Downloads(), redistFile)
	if err := fetch.Download(ctx, redist.URL, redistPath, fetch.Pin{SHA256: redist.SHA256, Size: redist.Size}, p); err != nil {
		return nil, fmt.Errorf("download %s: %w", redist.Name, err)
	}

	// A leftover of an interrupted or older splat must not stay in the sysroot.
	if err := os.RemoveAll(msvcDir); err != nil {
		return nil, fmt.Errorf("clear %s: %w", msvcDir, err)
	}
	p.Step("Unpacking the Microsoft C++ headers, libraries and Windows SDK")
	if err := runXwin(ctx, d, xwinExe(d), xwinArgs(d, chmanPath)); err != nil {
		return nil, err
	}
	// The cache holds about 1 GB that nothing reads again.
	if err := os.RemoveAll(d.XwinCache()); err != nil {
		return nil, fmt.Errorf("delete the xwin cache: %w", err)
	}

	if err := os.WriteFile(toolchainFile, []byte(toolchainText), 0o666); err != nil {
		return nil, fmt.Errorf("write toolchain file: %w", err)
	}
	if err := extractCRTDLLs(redistPath, crtDir); err != nil {
		return nil, err
	}
	// The marker goes last, so an interrupted run does it again.
	if err := fetch.WriteMarker(msvcDir, marker); err != nil {
		return nil, err
	}
	return result, nil
}

// xwinMarker identifies a finished splat. It covers everything that decides what
// the splat and the extracted DLLs hold.
func xwinMarker(xwin, chman, redist pins.Tool) string {
	sum := sha256.Sum256([]byte(strings.Join([]string{
		"xwin " + xwin.SHA256, "manifest " + chman.SHA256, "redist " + redist.SHA256,
		"crt " + xwinCRTVersion, "sdk " + xwinSDKVersion,
	}, "\n")))
	return hex.EncodeToString(sum[:])
}

func allRegular(files []string) bool {
	for _, f := range files {
		if info, err := os.Stat(f); err != nil || !info.Mode().IsRegular() {
			return false
		}
	}
	return true
}

func xwinExe(d workdir.Dir) string {
	return filepath.Join(toolDir(d, "xwin"), "xwin.exe")
}

// xwinArgs is the splat command line. --use-winsysroot-style gives the layout
// that clang's /winsysroot lookup expects, --preserve-ms-arch-notation keeps the
// directory name x64, and --disable-symlinks skips the symbolic links that fix
// letter case for case-sensitive file systems: they need a privilege on Windows
// and its file system does not need them.
// --manifest names the pinned channel manifest, so the splat does not depend on
// the channel that Microsoft moves. --cache-dir is passed because the default
// lies in the current directory.
func xwinArgs(d workdir.Dir, manifest string) []string {
	return []string{
		"--accept-license",
		"--cache-dir", d.XwinCache(),
		"--manifest", manifest,
		"--crt-version", xwinCRTVersion,
		"--sdk-version", xwinSDKVersion,
		"--arch", "x86_64",
		"--variant", "desktop",
		"splat",
		"--use-winsysroot-style",
		"--preserve-ms-arch-notation",
		"--disable-symlinks",
		"--output", d.Msvc(),
	}
}

// runXwin runs xwin with the child environment, so that proxy settings apply
// and the player's variables do not. Its output goes to the log; a failure
// returns the end of it.
func runXwin(ctx context.Context, d workdir.Dir, exe string, args []string) error {
	if err := os.MkdirAll(filepath.Dir(d.LogFile()), 0o777); err != nil {
		return err
	}
	log, err := os.OpenFile(d.LogFile(), os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o666)
	if err != nil {
		return fmt.Errorf("open log file: %w", err)
	}
	defer log.Close()
	fmt.Fprintf(log, "\n> %s %s\n", exe, strings.Join(args, " "))

	var tail tailBuffer
	out := io.MultiWriter(log, &tail)
	cmd := exec.CommandContext(ctx, exe, args...)
	cmd.Dir = d.Root
	cmd.Env = ChildEnv(d, Paths(d), nil)
	// The same writer for both streams makes os/exec use one pipe, which keeps
	// the lines in order.
	cmd.Stdout = out
	cmd.Stderr = out
	if err := cmd.Run(); err != nil {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		return fmt.Errorf("xwin failed: %w\n%s\nThe full output is in %s", err, tail.lastLines(xwinLogTailLines), d.LogFile())
	}
	return nil
}

// tailBuffer keeps the end of what is written to it.
type tailBuffer struct{ buf []byte }

// tailBufferLimit bounds the memory a long xwin run can use.
const tailBufferLimit = 64 << 10

func (t *tailBuffer) Write(b []byte) (int, error) {
	t.buf = append(t.buf, b...)
	if len(t.buf) > tailBufferLimit {
		t.buf = t.buf[len(t.buf)-tailBufferLimit:]
	}
	return len(b), nil
}

// ansiSequence matches the colour codes that xwin writes even when its output
// is not a console.
var ansiSequence = regexp.MustCompile("\x1b\\[[0-9;]*m")

func (t *tailBuffer) lastLines(n int) string {
	text := ansiSequence.ReplaceAllString(strings.ReplaceAll(string(t.buf), "\r\n", "\n"), "")
	lines := strings.Split(strings.TrimRight(text, "\n"), "\n")
	if len(lines) > n {
		lines = lines[len(lines)-n:]
	}
	return strings.Join(lines, "\n")
}

// compatVersion returns the _MSC_VER value of a CRT version: 14.52 is 19.52.
// The splat has no cl.exe for clang to ask, and clang would otherwise default to
// 19.33, while the Visual Studio path reports 19.52.
func compatVersion(crt string) (string, error) {
	major, minor, ok := strings.Cut(crt, ".")
	if !ok || major != "14" || minor == "" || strings.Trim(minor, "0123456789") != "" {
		return "", fmt.Errorf("CRT version %q is not 14.<minor>", crt)
	}
	return "19." + minor, nil
}

// renderToolchain fills the toolchain file template. The root is written into
// quoted CMake strings and passed to clang inside flags that lld-link splits at
// commas, so characters that would change their meaning are refused; the work
// directory rule keeps them out of the path.
func renderToolchain(root, crt string) (string, error) {
	if strings.ContainsAny(root, " ,;\"$\\") {
		return "", fmt.Errorf("sysroot path %q contains a space, comma, semicolon, quote, dollar sign or backslash", root)
	}
	compat, err := compatVersion(crt)
	if err != nil {
		return "", err
	}
	tmpl, err := template.New("toolchain.cmake").Option("missingkey=error").Parse(toolchainTemplate)
	if err != nil {
		return "", err
	}
	var out bytes.Buffer
	if err := tmpl.Execute(&out, struct{ Root, Compat string }{root, compat}); err != nil {
		return "", err
	}
	return out.String(), nil
}

// crtMemberPattern matches the x64 runtime DLLs in the redistributable package.
// The version directory (14.52.37025) differs from the package version
// (14.52.37029), and the CRT directory name (Microsoft.VC145.CRT) follows the
// toolset, so both are matched by pattern.
const crtMemberPattern = "Contents/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT/"

// extractCRTDLLs copies the four runtime DLLs of crtDLLNames out of the vsix, a
// zip file, into destDir. Only fixed base names are written, so no member name
// decides where a file goes.
func extractCRTDLLs(vsix, destDir string) error {
	zr, err := zip.OpenReader(vsix)
	if err != nil {
		return fmt.Errorf("open C++ runtime package: %w", err)
	}
	defer zr.Close()
	if err := os.MkdirAll(destDir, 0o777); err != nil {
		return err
	}
	for _, name := range crtDLLNames {
		var found *zip.File
		for _, f := range zr.File {
			if match, _ := path.Match(crtMemberPattern+name, f.Name); match && !f.FileInfo().IsDir() {
				if found != nil {
					return fmt.Errorf("C++ runtime package: %s occurs twice (%s, %s)", name, found.Name, f.Name)
				}
				found = f
			}
		}
		if found == nil {
			return fmt.Errorf("C++ runtime package: no %s under %s", name, crtMemberPattern)
		}
		if err := writeZipMember(found, filepath.Join(destDir, name)); err != nil {
			return fmt.Errorf("extract %s: %w", name, err)
		}
	}
	return nil
}

func writeZipMember(f *zip.File, dest string) (err error) {
	in, err := f.Open()
	if err != nil {
		return err
	}
	defer in.Close()
	tmp := dest + ".tmp"
	out, err := os.Create(tmp)
	if err != nil {
		return err
	}
	defer func() {
		if err != nil {
			out.Close()
			os.Remove(tmp)
		}
	}()
	// Reading to the end makes the zip reader check the CRC.
	if _, err := io.Copy(out, in); err != nil {
		return err
	}
	if err := out.Close(); err != nil {
		return err
	}
	return os.Rename(tmp, dest)
}
