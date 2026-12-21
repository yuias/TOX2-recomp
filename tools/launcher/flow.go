package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"

	"tox2-recomp/tools/launcher/internal/build"
	"tox2-recomp/tools/launcher/internal/english"
	"tox2-recomp/tools/launcher/internal/fetch"
	"tox2-recomp/tools/launcher/internal/output"
	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/source"
	"tox2-recomp/tools/launcher/internal/sysdeps"
	"tox2-recomp/tools/launcher/internal/toolchain"
	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/validate"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// steps are the actions of the flow that touch the network, the build tools or
// the system. The flow calls them through this table, so tests replace them and
// check the order without downloading or building anything. newSteps binds the
// real ones; the ones that exist only on Windows are bound by bindPlatform.
type steps struct {
	resolvePaths func(gameDir, pup string, interactive, noDialogs bool) (string, string, error)
	interactive  func() bool
	hddDir       func() (string, error)
	check        func(disc validate.Disc, pup, hddDir string, t pins.Target, p ui.Progress) []validate.Problem
	resolveWork  func(override string) (workdir.Dir, error)
	checkSpace   func(d workdir.Dir, gameDir string) error
	confirm      func(question string) (bool, error)
	elevated     func() bool

	detectVS        func(clangMajor int) (*toolchain.MSVC, error)
	provision       func(ctx context.Context, d workdir.Dir, tools []pins.Tool, names []string, p ui.Progress) error
	provisionXwin   func(ctx context.Context, d workdir.Dir, tools []pins.Tool, p ui.Progress) (*toolchain.MSVC, error)
	provisionVulkan func(ctx context.Context, d workdir.Dir, pin pins.Tool, p ui.Progress) (string, error)
	xwinLicenseURL  string

	checkout      func(ctx context.Context, git, repo, commit, dest string, env []string) error
	checkTarget   func(dest string, t pins.Target) error
	fetchRepoDeps func(ctx context.Context, src string, d workdir.Dir, p ui.Progress) (string, error)

	detectGameInput  func(msi string) (sysdeps.GameInputStatus, error)
	installGameInput func(msi string) (rebootNeeded bool, err error)

	defaultJobs func() (int, error)
	runBuild    func(ctx context.Context, cmds []build.Command, env []string, s *workdir.State, log io.Writer, p ui.Progress) error
	place       func(src, gameDir, image, hddDir string, crtDLLs []string, p ui.Progress) ([]string, error)

	// After the build, Windows only; nil skips them (tests, other systems).
	shortcut  func(exe string) (string, error) // makes the desktop shortcut and returns its path
	startGame func(exe string) error           // starts the game without waiting for it
}

func newSteps() *steps {
	s := &steps{
		resolvePaths: ui.ResolvePaths,
		interactive:  ui.IsInteractive,
		hddDir:       output.HddDir,
		check:        validate.Check,
		resolveWork:  workdir.Resolve,
		checkSpace:   func(d workdir.Dir, gameDir string) error { return d.CheckFreeSpace(gameDir) },
		confirm:      ui.Confirm,
		elevated:     func() bool { return false },

		provision:     toolchain.Provision,
		checkout:      source.Checkout,
		checkTarget:   source.CheckTarget,
		fetchRepoDeps: build.FetchRepoDeps,

		detectGameInput:  sysdeps.DetectGameInput,
		installGameInput: sysdeps.InstallGameInput,

		defaultJobs: func() (int, error) {
			ram, err := build.PhysicalMemory()
			if err != nil {
				return 1, err
			}
			return build.DefaultJobs(runtime.NumCPU(), ram), nil
		},
		runBuild: build.Run,
		place:    output.Place,
	}
	bindPlatform(s)
	return s
}

// flow holds the inputs of one run and what the steps have produced so far.
type flow struct {
	o      options
	repo   string // the repository to clone: --source-repo, else the injected one
	ref    string // the commit to build, lower case
	target pins.Target
	tools  []pins.Tool
	s      *steps
	out    io.Writer // progress and messages
	errOut io.Writer // problems that end the run
	p      ui.Progress

	// launcherCommit is the commit this launcher was built from, for messages.
	launcherCommit string
	// releasesURL is the page that holds newer launcher releases. It is empty
	// for a build without an injected repository.
	releasesURL string

	// Set while the run advances.
	work     *workdir.Dir // nil until the work directory is locked
	logPath  string       // empty until the log file is open
	warnings []string
	reboot   bool
	shortcut string // the desktop shortcut, empty until it is made
}

// errConsentDeclined ends the run before any download.
var errConsentDeclined = errors.New("the licences were not accepted, so nothing was downloaded")

// inputsRefusedError carries the problems of the validation step.
type inputsRefusedError struct{ problems []validate.Problem }

func (e *inputsRefusedError) Error() string {
	return fmt.Sprintf("%d problem(s) with the inputs", len(e.problems))
}

// pinnedClang is the name of the pin whose major version decides which Visual
// Studio versions are usable.
const pinnedClang = "llvm"

// run executes the flow and turns its outcome into an exit code and a message.
func (f *flow) run(ctx context.Context) int {
	err := f.execute(ctx)
	if err == nil {
		return exitOK
	}
	return f.report(ctx, err)
}

// outdatedURL finds the URL in the error of a pinned download that is gone or
// changed. fetch puts it in the message text only.
var outdatedURL = regexp.MustCompile(`https://[^\s"]+`)

func (f *flow) report(ctx context.Context, err error) int {
	var refused *inputsRefusedError
	var usage *ui.UsageError
	switch {
	// Only the context of the signal handler counts: fetch cancels derived
	// contexts itself, for example when a transfer stalls.
	case ctx.Err() != nil:
		fmt.Fprintln(f.errOut, "\nInterrupted.")
		if f.work != nil {
			fmt.Fprintf(f.errOut, "The progress is kept in %s; run the launcher again to continue.\n", f.work.Root)
		}
		return exitInterrupted
	case errors.As(err, &refused):
		fmt.Fprintln(f.errOut, "The inputs cannot be used:")
		for _, p := range refused.problems {
			if p.Path != "" {
				fmt.Fprintf(f.errOut, "  - %s (%s)\n", p.Message, p.Path)
			} else {
				fmt.Fprintf(f.errOut, "  - %s\n", p.Message)
			}
		}
		return exitInputRefuse
	case errors.As(err, &usage):
		fmt.Fprintf(f.errOut, "tox2-launcher: %v\n", usage)
		return exitUsage
	case errors.Is(err, fetch.ErrOutdated):
		fmt.Fprintln(f.errOut, f.outdatedMessage(err))
		return exitFailure
	case errors.Is(err, errConsentDeclined), errors.Is(err, ui.ErrCancelled):
		fmt.Fprintf(f.errOut, "tox2-launcher: %v\n", err)
		return exitFailure
	}
	fmt.Fprintf(f.errOut, "tox2-launcher: %v\n", err)
	if f.work != nil {
		fmt.Fprintf(f.errOut, "The work directory is kept: %s\n", f.work.Root)
		if f.logPath != "" {
			fmt.Fprintf(f.errOut, "The log file is %s\n", f.logPath)
		}
	}
	return exitFailure
}

// outdatedMessage is the one message of a launcher release whose pins no longer
// work.
func (f *flow) outdatedMessage(err error) string {
	what := "a pinned download is no longer available or has changed"
	if u := strings.TrimRight(outdatedURL.FindString(err.Error()), ".,:;)"); u != "" {
		what = u + " is no longer available or has changed"
	}
	newest := "Get the newest launcher release."
	if f.releasesURL != "" {
		newest = "Get the newest launcher from " + f.releasesURL + "."
	}
	return "This launcher release is out of date: " + what + ". " + newest
}

func (f *flow) say(format string, args ...any) { fmt.Fprintf(f.out, format+"\n", args...) }

// warn shows a warning now and repeats it in the final summary.
func (f *flow) warn(format string, args ...any) {
	msg := fmt.Sprintf(format, args...)
	f.warnings = append(f.warnings, msg)
	f.p.Warn(msg)
}

// toolNames are the pins the build needs; the Microsoft ones only on the xwin
// path.
func toolNames(xwin bool) []string {
	names := []string{"mingit", "llvm", "cmake", "ninja", "python", "vulkan-sdk"}
	if xwin {
		names = append(names, "xwin", "vs-channel-manifest", "vc-crt-redist")
	}
	return names
}

func (f *flow) execute(ctx context.Context) error {
	s, p := f.s, f.p
	if s.elevated() {
		p.Warn("The launcher is running with administrator rights. It does not need them; continuing.")
	}

	// The player's inputs, checked before anything is downloaded.
	hddDir, err := s.hddDir()
	if err != nil {
		return err
	}
	last, err := f.offerLastInputs(ctx, hddDir)
	if err != nil {
		return err
	}
	gameDir, pup, err := s.resolvePaths(last.GameDir, last.Pup, s.interactive(), f.o.noDialogs)
	if err != nil {
		return err
	}
	disc, closeDisc, err := f.openDisc(gameDir)
	if err != nil {
		return err
	}
	defer closeDisc()
	// The game is placed in <gameDir>/tox2-pvp: in the disc folder, or next to the disc image.
	gameDir = disc.Root
	if problems := s.check(disc, pup, hddDir, f.target, p); len(problems) > 0 {
		return &inputsRefusedError{problems}
	}
	usa, err := f.resolveUSA(last.USA)
	if err != nil {
		return err
	}
	var eng *englishText
	var dlc *english.DLC
	dlcIn := ""
	if usa != "" {
		e, closeEnglish, err := f.prepareEnglish(disc, usa)
		if err != nil {
			return err
		}
		defer closeEnglish()
		eng = e
		if dlcIn, err = f.resolveDLC(last.DLC); err != nil {
			return err
		}
		if dlcIn != "" {
			if dlc, err = f.prepareDLC(dlcIn); err != nil {
				return err
			}
		}
	} else {
		f.say("English text: no North American copy given, the game text stays Japanese.")
		if f.o.dlcDir != "" {
			f.warn("The English DLC needs the English text (--usa-dir); the DLC is not installed.")
		}
	}
	if err := saveLastInputs(hddDir, lastInputs{GameDir: disc.Path, Pup: pup, USA: usa, DLC: dlcIn}); err != nil {
		f.warn("The chosen files could not be remembered for the next update (%v).", err)
	}

	// The work directory.
	d, err := s.resolveWork(f.o.workDir)
	if err != nil {
		return err
	}
	unlock, err := d.Lock()
	if err != nil {
		return err
	}
	// The lock file cannot be deleted while it is open, and Remove needs it gone.
	defer unlock()
	f.work = &d
	if err := s.checkSpace(d, gameDir); err != nil {
		return err
	}
	if err := d.Prepare(); err != nil {
		return err
	}
	// O_APPEND because other code (the xwin step) opens the same file by itself.
	logFile, err := os.OpenFile(d.LogFile(), os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o666)
	if err != nil {
		return fmt.Errorf("open the log file: %w", err)
	}
	defer logFile.Close()
	f.logPath = d.LogFile()
	fmt.Fprintf(logFile, "# tox2-launcher %s, building commit %s\n", version, f.ref)

	// The plan and the consents.
	llvm, err := pins.Find(f.tools, pinnedClang)
	if err != nil {
		return err
	}
	clangMajor, err := strconv.Atoi(strings.SplitN(llvm.Version, ".", 2)[0])
	if err != nil {
		return fmt.Errorf("tool pin %s: the version %q has no major number", llvm.Name, llvm.Version)
	}
	var msvc *toolchain.MSVC
	if !f.o.forceXwin {
		if msvc, err = s.detectVS(clangMajor); err != nil {
			// A broken Visual Studio installation must not stop a player who can
			// build with the downloaded toolchain.
			f.warn("Visual Studio could not be checked (%v); the Microsoft toolchain is downloaded instead.", err)
			msvc = nil
		}
	}
	xwin := msvc == nil
	// The toolchain is part of the state key: a build tree configured for
	// Visual Studio must not be reused by a later run on the xwin path, or the
	// other way round. A changed key resets the steps but keeps the downloads.
	toolchainKind := "vs"
	if xwin {
		toolchainKind = "xwin"
	}
	state, err := d.LoadState(f.ref+"+"+toolchainKind, f.target.EbootBin.SHA256)
	if err != nil {
		return err
	}
	jobs := f.o.jobs
	if jobs <= 0 {
		var jerr error
		if jobs, jerr = s.defaultJobs(); jerr != nil {
			f.warn("The amount of memory is unknown (%v); building with one job.", jerr)
		}
	}
	if err := f.consent(ctx, d, gameDir, xwin, jobs); err != nil {
		return err
	}

	// The inputs are copied while the player is still here: a file that changed
	// after validation is found now, not after the downloads.
	if err := f.copyInputs(d, disc, pup, state); err != nil {
		return err
	}

	// The source and what its pins name.
	paths := toolchain.Paths(d)
	gitEnv := toolchain.ChildEnv(d, paths, nil)
	if err := s.provision(ctx, d, f.tools, []string{"mingit"}, p); err != nil {
		return err
	}
	p.Step("Fetching the source")
	if err := s.checkout(ctx, paths.Git, f.repo, f.ref, d.Src(), gitEnv); err != nil {
		return err
	}
	if err := s.checkTarget(d.Src(), f.target); err != nil {
		return fmt.Errorf("the source checked out at commit %s does not match this launcher (built from commit %s): %w",
			f.ref, orNone(f.launcherCommit), err)
	}
	p.Done()
	msi, err := s.fetchRepoDeps(ctx, d.Src(), d, p)
	if err != nil {
		return err
	}
	if !f.o.skipGameInput {
		f.gameInput(msi)
	}

	// The remaining tools.
	if err := s.provision(ctx, d, f.tools, []string{"llvm", "cmake", "ninja", "python"}, p); err != nil {
		return err
	}
	vulkan, err := pins.Find(f.tools, "vulkan-sdk")
	if err != nil {
		return err
	}
	sdk, err := s.provisionVulkan(ctx, d, vulkan, p)
	if err != nil {
		return err
	}
	if xwin {
		if msvc, err = s.provisionXwin(ctx, d, f.tools, p); err != nil {
			return err
		}
	}

	// The build.
	cfg := build.Config{Work: d, Src: d.Src(), Tools: paths, MSVC: msvc, VulkanSDK: sdk, Jobs: jobs}
	cfg.Env = build.Environment(cfg)
	if err := s.runBuild(ctx, build.Plan(cfg), cfg.Env, state, logFile, p); err != nil {
		return err
	}

	// The output.
	image := ""
	if disc.Image {
		image = filepath.Base(disc.Path)
	}
	placeWarnings, err := s.place(d.Src(), gameDir, image, hddDir, msvc.CRTDLLs, p)
	if err != nil {
		return err
	}
	for _, w := range placeWarnings {
		f.warn("%s", w)
	}
	if eng != nil {
		if err := f.installEnglish(ctx, hddDir, eng); err != nil {
			return err
		}
	}
	if dlc != nil {
		if err := f.installDLC(hddDir, dlc); err != nil {
			return err
		}
	}
	// The PvP build keeps its own saves, started as a copy of the normal build's.
	if msg, err := output.CopySaves(hddDir); err != nil {
		f.warn("%v. The PvP build starts without saves; copy them into %s by hand.", err, hddDir)
	} else if msg != "" {
		f.say("%s", msg)
	}

	// Cleanup and summary. The log and the lock are released first,
	// because Windows cannot delete an open file.
	logFile.Close()
	unlock()
	if f.o.keepWork {
		f.say("The work directory is kept: %s", d.Root)
	} else if err := d.Remove(); err != nil {
		f.warn("The work directory %s could not be deleted (%v). It can be deleted by hand.", d.Root, err)
	}
	exe := filepath.Join(gameDir, "tox2-pvp", "bin", "tox2_game.exe")
	if s.shortcut != nil {
		if lnk, err := s.shortcut(exe); err != nil {
			f.warn("The desktop shortcut could not be made (%v). Start the game from %s.", err, exe)
		} else {
			f.shortcut = lnk
		}
	}
	f.summary(gameDir, hddDir)
	f.offerStart(ctx, exe)
	return nil
}

// offerLastInputs returns the inputs to use: the ones given as arguments, else the ones of the last
// run when the player keeps them, else empty (the dialogs open). Without a console to ask on, the
// remembered ones are used as they are.
func (f *flow) offerLastInputs(ctx context.Context, hddDir string) (lastInputs, error) {
	if f.o.gameDir != "" || f.o.pup != "" {
		return lastInputs{GameDir: f.o.gameDir, Pup: f.o.pup}, nil
	}
	last, ok := loadLastInputs(hddDir)
	if !ok {
		return lastInputs{}, nil
	}
	last.USA = existing(last.USA)
	last.DLC = existing(last.DLC)
	if last.USA == "" {
		last.DLC = ""
	}
	f.say("Files from the last run:")
	f.say("  disc:          %s", last.GameDir)
	f.say("  PS3UPDAT.PUP:  %s", last.Pup)
	if last.USA != "" {
		f.say("  English from: %s", last.USA)
	}
	if last.DLC != "" {
		f.say("  DLC from:     %s", last.DLC)
	}
	if !f.s.interactive() {
		return last, nil
	}
	same, err := f.ask(ctx, "Use the same files again?")
	if err != nil || !same {
		return lastInputs{}, err
	}
	return last, nil
}

// offerStart asks whether to start the game now. It only asks on a console; a failed start is shown
// and does not change the outcome of the run.
func (f *flow) offerStart(ctx context.Context, exe string) {
	if f.s.startGame == nil || !f.s.interactive() {
		return
	}
	start, err := f.ask(ctx, "Start the game now?")
	if err != nil || !start {
		return
	}
	if err := f.s.startGame(exe); err != nil {
		f.say("The game could not be started (%v). Start it from %s.", err, exe)
		return
	}
	f.say("The game is starting. This window can be closed.")
}

// consent prints what the run will download and use, and asks once for the
// licences that apply. Nothing has been downloaded when it declines.
func (f *flow) consent(ctx context.Context, d workdir.Dir, gameDir string, xwin bool, jobs int) error {
	var total int64
	f.say("")
	f.say("The launcher downloads the build tools into %s and builds the game from them.", d.Root)
	f.say("Downloads:")
	for _, name := range toolNames(xwin) {
		t, err := pins.Find(f.tools, name)
		if err != nil {
			return err
		}
		total += t.Size
		f.say("  %s %s (%s)", t.Name, t.Version, formatMiB(t.Size))
	}
	f.say("  FFmpeg and the GameInput package, as pinned by the source (sizes are known after the source download)")
	f.say("Total of the listed files: %s", formatMiB(total))
	if xwin {
		f.say("C++ toolchain: downloaded from Microsoft")
	} else {
		f.say("C++ toolchain: the installed Visual Studio")
	}
	f.say("Disk space: %s in the work directory, %s in %s", formatGiB(workdir.WorkPeak+workdir.WorkPeak/10),
		formatGiB(workdir.OutputSize+workdir.OutputSize/10), gameDir)
	f.say("Build jobs: %d", jobs)
	if f.o.skipGameInput {
		f.say("GameInput runtime: skipped")
	} else {
		f.say("GameInput runtime: checked after the source download; a UAC prompt may follow")
	}

	f.say("Licences that apply:")
	if xwin {
		f.say("  Microsoft C++ runtime and Windows SDK: %s", f.s.xwinLicenseURL)
	}
	f.say("  LunarG Vulkan SDK terms (the SDK files are taken from the installer downloaded from vulkan.lunarg.com)")
	if f.o.acceptLicenses {
		f.say("Accepted with --accept-licenses.")
		return nil
	}
	ok, err := f.ask(ctx, "Do you accept these licences and want to continue?")
	if err != nil {
		return fmt.Errorf("the answer could not be read (%w); use --accept-licenses to run without a prompt", err)
	}
	if !ok {
		return errConsentDeclined
	}
	return nil
}

// ask puts a yes/no question to the player. A read of stdin cannot be
// interrupted, so it runs beside the context: Ctrl+C then ends the run at once.
func (f *flow) ask(ctx context.Context, question string) (bool, error) {
	type answer struct {
		ok  bool
		err error
	}
	c := make(chan answer, 1)
	go func() {
		ok, err := f.s.confirm(question)
		c <- answer{ok, err}
	}()
	select {
	case a := <-c:
		return a.ok, a.err
	case <-ctx.Done():
		return false, ctx.Err()
	}
}

// copyInputs copies EBOOT.BIN and the PUP into the work directory unless an
// earlier run of this state has done it and both copies are still there.
func (f *flow) copyInputs(d workdir.Dir, disc validate.Disc, pup string, state *workdir.State) error {
	const step = "copy-inputs"
	copies := []string{filepath.Join(d.Inputs(), "EBOOT.BIN"), filepath.Join(d.Inputs(), "PS3UPDAT.PUP")}
	if state.Done(step) {
		complete := true
		for _, c := range copies {
			if info, err := os.Stat(c); err != nil || !info.Mode().IsRegular() {
				complete = false
			}
		}
		if complete {
			return nil
		}
	}
	eboot := func() (io.ReadCloser, int64, error) { return disc.Open("PS3_GAME/USRDIR/EBOOT.BIN") }
	if err := d.CopyInputs(eboot, pup, f.target, f.p); err != nil {
		return err
	}
	return state.MarkDone(step)
}

// gameInput checks the GameInput runtime and offers to install it. Every
// failure is a warning: the game starts without it, only the gamepads are off.
func (f *flow) gameInput(msi string) {
	const without = "Gamepads stay disabled until the GameInput runtime is installed. " +
		"Run the launcher again to retry, or install the Microsoft GameInput redistributable yourself."
	status, err := f.s.detectGameInput(msi)
	if err != nil {
		f.warn("The GameInput runtime could not be checked (%v). %s", err, without)
		return
	}
	if status.Installed {
		f.say("GameInput runtime: installed (%s)", status.Version)
		return
	}
	f.say("Administrator rights are needed to install the GameInput runtime. A UAC prompt follows.")
	reboot, err := f.s.installGameInput(msi)
	switch {
	case errors.Is(err, sysdeps.ErrDeclined):
		f.warn("The GameInput runtime was not installed. %s", without)
		return
	case err != nil:
		f.warn("The GameInput runtime could not be installed (%v). %s", err, without)
		return
	}
	if reboot {
		f.reboot = true
	}
	if status, err := f.s.detectGameInput(msi); err != nil || !status.Installed {
		f.warn("The GameInput runtime is still not registered after the install. %s", without)
	}
}

func (f *flow) summary(gameDir, hddDir string) {
	f.say("")
	f.say("Done. Start the game with %s", filepath.Join(gameDir, "tox2-pvp", "bin", "tox2_game.exe"))
	if f.shortcut != "" {
		f.say("Desktop shortcut: %s", f.shortcut)
	}
	f.say("Save data: %s", hddDir)
	if f.reboot {
		f.say("Restarting Windows is recommended to finish the GameInput runtime install.")
	}
	for _, w := range f.warnings {
		f.say("Warning: %s", w)
	}
}

func formatMiB(n int64) string { return fmt.Sprintf("%.0f MiB", float64(n)/(1<<20)) }

func formatGiB(n int64) string { return fmt.Sprintf("%.1f GiB", float64(n)/(1<<30)) }

// fullCommit is the shape source.Checkout accepts: a complete SHA-1 or SHA-256
// object name.
var fullCommit = regexp.MustCompile(`^(?:[0-9a-fA-F]{40}|[0-9a-fA-F]{64})$`)
