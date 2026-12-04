package toolchain

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"tox2-recomp/tools/launcher/internal/workdir"
)

// writePythonPth replaces the python<MAJOR><MINOR>._pth file of the embeddable
// distribution. While the file exists, the interpreter ignores the registry,
// the user site directory and PYTHON* variables, so an installed Python cannot
// change what the emit tools import. The shipped file lacks the repository's
// tools directory, which holds the ps3recomp package that ps3tool.py imports;
// it is added relative to the file, so it holds wherever the work directory is.
func writePythonPth(d workdir.Dir, version string) error {
	fields := strings.Split(version, ".")
	if len(fields) < 2 {
		return fmt.Errorf("python version %q has no minor number", version)
	}
	major, errMajor := strconv.Atoi(fields[0])
	minor, errMinor := strconv.Atoi(fields[1])
	if errMajor != nil || errMinor != nil {
		return fmt.Errorf("python version %q is not numeric", version)
	}
	dir := toolDir(d, "python")
	tools, err := filepath.Rel(dir, filepath.Join(d.Src(), "tools"))
	if err != nil {
		return fmt.Errorf("python search path: %w", err)
	}
	stem := fmt.Sprintf("python%d%d", major, minor)
	content := stem + ".zip\r\n.\r\n" + tools + "\r\n"
	return os.WriteFile(filepath.Join(dir, stem+"._pth"), []byte(content), 0o666)
}
