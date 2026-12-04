// Command tox2-launcher builds and places the game from a player's decrypted
// disc folder and firmware update file in one run.
package main

import (
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"strings"
)

// Exit codes documented in the usage text.
const (
	exitOK          = 0
	exitFailure     = 1
	exitUsage       = 2
	exitInputRefuse = 3 // input refused by validation; returned once the flow is wired
	exitInterrupted = 130
)

// version is set by the release build with -X main.version. sourceCommit and
// sourceRepo are injected by CI so that no repository URL is committed. A
// local build leaves them empty and needs --source-repo and --source-ref.
var (
	version      = "dev"
	sourceCommit string
	sourceRepo   string
)

const usageText = `Usage: tox2-launcher [options]

Builds the game from a decrypted disc folder (the directory that contains
PS3_GAME) and PS3UPDAT.PUP (firmware 4.93), and places it in <game-dir>/tox2/.

Inputs:
  --game-dir DIR        decrypted disc folder; a folder dialog opens if omitted
  --pup FILE            PS3UPDAT.PUP; a file dialog opens if omitted
  --no-dialogs          never open a dialog; a missing input is a usage error

Build:
  --work-dir DIR        work directory (ASCII only, no spaces, at most 90 characters)
  --jobs N              parallel compile jobs (default: chosen from CPUs and memory)
  --force-xwin          download the Microsoft CRT and Windows SDK instead of using Visual Studio
  --keep-work-dir       keep the work directory after a successful run
  --accept-licenses     accept the Microsoft and LunarG licences without asking
  --skip-gameinput      do not check for or install the GameInput runtime

Source:
  --source-repo URL|PATH  repository to build from (required for local builds)
  --source-ref COMMIT     commit to build (required for local builds)

Other:
  --version             print the launcher version, source commit and repository
  --help                print this text

Exit codes: 0 success, 1 failure, 2 usage error, 3 input refused by validation,
130 interrupted.
`

type options struct {
	gameDir, pup, workDir     string
	jobs                      int
	forceXwin, acceptLicenses bool
	skipGameInput, keepWork   bool
	noDialogs                 bool
	sourceRepo, sourceRef     string
	showVersion               bool
}

func main() {
	os.Exit(run(os.Args[1:], os.Stdout, os.Stderr))
}

func parseArgs(args []string) (options, error) {
	var o options
	fs := flag.NewFlagSet("tox2-launcher", flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	fs.Usage = func() {}
	fs.StringVar(&o.gameDir, "game-dir", "", "")
	fs.StringVar(&o.pup, "pup", "", "")
	fs.StringVar(&o.workDir, "work-dir", "", "")
	fs.IntVar(&o.jobs, "jobs", 0, "")
	fs.BoolVar(&o.forceXwin, "force-xwin", false, "")
	fs.BoolVar(&o.acceptLicenses, "accept-licenses", false, "")
	fs.BoolVar(&o.skipGameInput, "skip-gameinput", false, "")
	fs.BoolVar(&o.keepWork, "keep-work-dir", false, "")
	fs.BoolVar(&o.noDialogs, "no-dialogs", false, "")
	fs.StringVar(&o.sourceRepo, "source-repo", "", "")
	fs.StringVar(&o.sourceRef, "source-ref", "", "")
	fs.BoolVar(&o.showVersion, "version", false, "")
	if err := fs.Parse(args); err != nil {
		return o, err
	}
	if fs.NArg() > 0 {
		return o, fmt.Errorf("unexpected argument %q", fs.Arg(0))
	}
	if o.jobs < 0 {
		return o, errors.New("--jobs must not be negative")
	}
	return o, nil
}

func run(args []string, stdout, stderr io.Writer) int {
	o, err := parseArgs(args)
	if errors.Is(err, flag.ErrHelp) {
		fmt.Fprint(stdout, usageText)
		return exitOK
	}
	if err != nil {
		fmt.Fprintf(stderr, "tox2-launcher: %v\n\n%s", err, usageText)
		return exitUsage
	}

	repo, ref := o.sourceRepo, o.sourceRef
	if repo == "" {
		repo = sourceRepo
	}
	if ref == "" {
		ref = sourceCommit
	}

	if o.showVersion {
		fmt.Fprintf(stdout, "tox2-launcher %s\nsource commit: %s\nrepository: %s\n",
			version, orNone(ref), orNone(repo))
		return exitOK
	}

	if repo == "" || ref == "" {
		fmt.Fprintf(stderr, "tox2-launcher: this build has no source to build from; "+
			"pass --source-repo and --source-ref\n")
		return exitUsage
	}
	if strings.HasPrefix(ref, "-") {
		fmt.Fprintf(stderr, "tox2-launcher: --source-ref must be a commit, not an option\n")
		return exitUsage
	}

	fmt.Fprintln(stderr, "tox2-launcher: the build flow is not implemented yet")
	return exitFailure
}

func orNone(s string) string {
	if s == "" {
		return "(none)"
	}
	return s
}
