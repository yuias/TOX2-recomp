// Command tox2-launcher builds and places the game from a player's decrypted
// disc folder and firmware update file in one run.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/signal"
	"strings"
	"syscall"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
)

// Exit codes documented in the usage text.
const (
	exitOK          = 0
	exitFailure     = 1
	exitUsage       = 2
	exitInputRefuse = 3 // input refused by validation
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
  --licenses            print the notices of the software inside this launcher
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
	showVersion, showLicenses bool
}

func main() {
	// The console belongs to this process alone after a double-click; it closes
	// at exit, so the last lines are kept on screen until Enter.
	owns := ui.OwnsConsole()
	restore := ui.SetupConsole()
	// SIGTERM is what Go reports for a closed console window.
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	code := run(ctx, os.Args[1:], os.Stdout, os.Stderr)
	stop()
	if owns {
		ui.PressEnterToClose()
	}
	restore()
	os.Exit(code)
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
	fs.BoolVar(&o.showLicenses, "licenses", false, "")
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

// licensesText is what --licenses prints.
func licensesText() string {
	return "No third-party notices are embedded in this build of the launcher.\n"
}

func run(ctx context.Context, args []string, stdout, stderr io.Writer) int {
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
	if o.showLicenses {
		fmt.Fprint(stdout, licensesText())
		return exitOK
	}

	if repo == "" || ref == "" {
		fmt.Fprintf(stderr, "tox2-launcher: this build has no source to build from; "+
			"pass --source-repo and --source-ref\n")
		return exitUsage
	}
	if strings.HasPrefix(repo, "-") {
		fmt.Fprintf(stderr, "tox2-launcher: --source-repo must be a URL or a path, not an option\n")
		return exitUsage
	}
	// Checked here because the checkout runs only after the downloads of the
	// first steps and the player's consent.
	if !fullCommit.MatchString(ref) {
		fmt.Fprintf(stderr, "tox2-launcher: the source commit %q is not a full commit hash (40 hexadecimal digits)\n", ref)
		return exitUsage
	}

	if err := platformSupported(); err != nil {
		fmt.Fprintf(stderr, "tox2-launcher: %v\n", err)
		return exitFailure
	}
	target, err := pins.LoadTarget()
	if err != nil {
		fmt.Fprintf(stderr, "tox2-launcher: %v\n", err)
		return exitFailure
	}
	tools, err := pins.Tools()
	if err != nil {
		fmt.Fprintf(stderr, "tox2-launcher: %v\n", err)
		return exitFailure
	}

	f := &flow{
		o:              o,
		repo:           repo,
		ref:            strings.ToLower(ref),
		target:         target,
		tools:          tools,
		s:              newSteps(),
		out:            stdout,
		errOut:         stderr,
		p:              ui.NewConsoleProgress(stdout),
		launcherCommit: sourceCommit,
	}
	f.releasesURL = releasesURL(sourceRepo, o.sourceRepo)
	return f.run(ctx)
}

// releasesURL returns the page of launcher releases, derived from the injected
// repository. A repository chosen with --source-repo says nothing about where
// releases are published, so it gives none.
func releasesURL(injected, override string) string {
	if override != "" || !strings.HasPrefix(injected, "https://") {
		return ""
	}
	return strings.TrimSuffix(injected, ".git") + "/releases"
}

func orNone(s string) string {
	if s == "" {
		return "(none)"
	}
	return s
}
