package build

import (
	"cmp"
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"tox2-recomp/tools/launcher/internal/ui"
	"tox2-recomp/tools/launcher/internal/workdir"
)

// pipeDelay is how long Wait lets the output pipe stay open after a command
// ended or was cancelled. A process that outlived the command and holds the pipe
// would otherwise block the run.
const pipeDelay = 10 * time.Second

// Run runs cmds in order with env as the whole environment. Their output goes to
// log, and the step headings and build progress go to p.
//
// A step that state s lists as done is skipped when its output files still
// exist, unless an earlier step ran in this call: a step may depend on the
// result of the one before it, and the configure steps leave the same file
// behind. A finished step is recorded in s. s may be nil.
//
// On Windows every command runs in a Job Object that is closed when Run returns,
// so cancelling the context, or the launcher dying, leaves no compiler behind.
// A failed command gives an error that holds the last lines of its output. When
// log is a file, the error names it.
func Run(ctx context.Context, cmds []Command, env []string, s *workdir.State, log io.Writer, p ui.Progress) error {
	if len(env) == 0 {
		// os/exec would give the child the launcher's own environment.
		return errors.New("run build: no environment given")
	}
	// Run owns the status format because it parses the status lines.
	env = append(slices.Clone(env), "NINJA_STATUS="+ninjaStatus)

	j, err := newJob()
	if err != nil {
		return err
	}
	defer j.close()

	reran := false
	for _, c := range cmds {
		if len(c.Args) == 0 || !filepath.IsAbs(c.Args[0]) {
			// A bare name would be looked up on the player's PATH.
			return fmt.Errorf("step %s: the tool is not given by an absolute path", c.ID)
		}
		stateKey := "build:" + c.ID
		info := steps[c.ID]
		if !reran && s != nil && s.Done(stateKey) && outputsExist(c.Dir, info.outputs) {
			fmt.Fprintf(log, "\n# step %s is already done\n", c.ID)
			continue
		}
		reran = true

		title := cmp.Or(info.title, c.ID)
		p.Step(title)
		err := runCommand(ctx, j, c, env, log, p)
		p.Done()
		if err != nil {
			if ctx.Err() != nil {
				return ctx.Err()
			}
			return fmt.Errorf("%s failed: %w", title, withLogName(err, log))
		}
		if s != nil {
			if err := s.MarkDone(stateKey); err != nil {
				return err
			}
		}
	}
	return nil
}

func outputsExist(dir string, rel []string) bool {
	for _, r := range rel {
		if info, err := os.Stat(filepath.Join(dir, filepath.FromSlash(r))); err != nil || !info.Mode().IsRegular() {
			return false
		}
	}
	return true
}

// commandError is a failed command with the end of its output.
type commandError struct {
	err  error
	tail string
	log  string
}

func (e *commandError) Error() string {
	msg := e.err.Error() + "\n" + e.tail
	if e.log != "" {
		msg += "\nThe full output is in " + e.log
	}
	return msg
}

func (e *commandError) Unwrap() error { return e.err }

// withLogName adds the log's file name to a command error, when log is a file.
func withLogName(err error, log io.Writer) error {
	var ce *commandError
	if f, ok := log.(interface{ Name() string }); ok && errors.As(err, &ce) {
		ce.log = f.Name()
	}
	return err
}

func runCommand(ctx context.Context, j *job, c Command, env []string, log io.Writer, p ui.Progress) error {
	fmt.Fprintf(log, "\n> %s\n", strings.Join(c.Args, " "))

	// Only ninja prints status lines. Other tools may print text of the same
	// shape, which must not reach the progress line.
	isBuild := slices.Contains(c.Args[1:], "--build")
	sink := &lineSink{log: log}
	if isBuild {
		sink.onLine = func(line string) {
			if done, total, ok := parseNinjaStatus(line); ok {
				p.Count(done, total)
			}
		}
	}

	cmd := exec.CommandContext(ctx, c.Args[0], c.Args[1:]...)
	cmd.Dir = c.Dir
	cmd.Env = env
	// The same writer for both streams makes os/exec use one pipe, which keeps the
	// lines in order.
	cmd.Stdout = sink
	cmd.Stderr = sink
	cmd.Cancel = func() error { return j.kill(cmd) }
	cmd.WaitDelay = pipeDelay
	if err := j.start(cmd); err != nil {
		return fmt.Errorf("start %s: %w", filepath.Base(c.Args[0]), err)
	}
	// A cancel that arrived before the process joined the job has not reached it.
	if ctx.Err() != nil {
		j.kill(cmd)
	}
	err := cmd.Wait()
	sink.flush()
	// ErrWaitDelay: the command succeeded, but a process it left behind kept the
	// pipe open. The output was complete.
	if err != nil && !errors.Is(err, exec.ErrWaitDelay) {
		return &commandError{err: err, tail: sink.lastLines()}
	}
	return nil
}
