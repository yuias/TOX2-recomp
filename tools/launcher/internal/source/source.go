// Package source fetches the repository source the launcher builds: a shallow
// checkout of one commit with its submodules, and the check that the checked-out
// config/target.json agrees with the pins built into the launcher.
package source

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
	"time"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/ui"
)

// commitPattern accepts a full SHA-1 or SHA-256 object name. An abbreviation is
// refused because servers do not resolve it when it is fetched by name, and the
// result is compared with `git rev-parse HEAD`. The pattern also keeps a value
// that starts with "-" from being read as an option.
var commitPattern = regexp.MustCompile(`^(?:[0-9a-f]{40}|[0-9a-f]{64})$`)

// submoduleJobs is the number of submodules updated at once.
const submoduleJobs = "4"

// Checkout makes dest a shallow checkout of commit from repo, with the
// submodules at their recorded commits. repo is a URL or a local path, git the
// absolute path of the git executable, and env the child environment (it must
// hide the player's git configuration, see toolchain.ChildEnv).
//
// An existing checkout of the same commit with initialised submodules is kept.
// Any other content of dest is deleted first, so an interrupted earlier attempt
// cannot leave a half-written tree behind.
func Checkout(ctx context.Context, git, repo, commit, dest string, env []string) error {
	if !filepath.IsAbs(git) {
		return fmt.Errorf("git path %q is not absolute", git)
	}
	if !filepath.IsAbs(dest) || filepath.Dir(dest) == dest {
		return fmt.Errorf("checkout directory %q must be an absolute path that is not a volume root", dest)
	}
	commit = strings.ToLower(commit)
	if !commitPattern.MatchString(commit) {
		return &ui.UsageError{Msg: fmt.Sprintf("source ref %q is not a full commit hash (40 hexadecimal digits)", commit)}
	}
	if repo == "" || strings.HasPrefix(repo, "-") {
		return &ui.UsageError{Msg: fmt.Sprintf("source repository %q is not a URL or a path", repo)}
	}
	// A local path is made absolute so it does not depend on the working directory
	// of the git commands.
	if info, err := os.Stat(repo); err == nil && info.IsDir() {
		if repo, err = filepath.Abs(repo); err != nil {
			return fmt.Errorf("resolve source repository: %w", err)
		}
	}

	if ok, err := checkoutIsCurrent(ctx, git, commit, dest, env); err != nil {
		return err
	} else if ok {
		return nil
	}

	if err := os.RemoveAll(dest); err != nil {
		return fmt.Errorf("delete the previous checkout: %w", err)
	}
	if err := os.MkdirAll(dest, 0o777); err != nil {
		return fmt.Errorf("create checkout directory: %w", err)
	}
	steps := [][]string{
		{"init", "--quiet"},
		// The setting is stored in the clone's own configuration as well, so later
		// git commands run by the build see it.
		{"config", "core.autocrlf", "false"},
		// "--" and a validated commit keep both values from being taken as options.
		{"remote", "add", "--", "origin", repo},
		{"fetch", "--quiet", "--depth", "1", "--no-tags", "origin", commit},
		{"checkout", "--quiet", "--detach", "FETCH_HEAD"},
		{"submodule", "update", "--init", "--depth", "1", "--jobs", submoduleJobs},
	}
	for _, args := range steps {
		if _, err := runGit(ctx, git, dest, env, args...); err != nil {
			return err
		}
	}
	return verify(ctx, git, commit, dest, env)
}

// checkoutIsCurrent reports whether dest already holds the verified checkout of
// commit. A directory that is missing, is not a repository, or holds another
// commit is not an error; the caller replaces it.
func checkoutIsCurrent(ctx context.Context, git, commit, dest string, env []string) (bool, error) {
	if _, err := os.Stat(filepath.Join(dest, ".git")); err != nil {
		if errors.Is(err, fs.ErrNotExist) {
			return false, nil
		}
		return false, fmt.Errorf("inspect the previous checkout: %w", err)
	}
	if err := verify(ctx, git, commit, dest, env); err != nil {
		if ctx.Err() != nil {
			return false, ctx.Err()
		}
		return false, nil
	}
	return true, nil
}

// verify checks that HEAD is commit and that every submodule is initialised and
// at the commit the superproject records.
func verify(ctx context.Context, git, commit, dest string, env []string) error {
	head, err := runGit(ctx, git, dest, env, "rev-parse", "HEAD")
	if err != nil {
		return err
	}
	if got := strings.TrimSpace(head); got != commit {
		return fmt.Errorf("the checkout is at %s, expected %s", got, commit)
	}
	status, err := runGit(ctx, git, dest, env, "submodule", "status")
	if err != nil {
		return err
	}
	// The first character of a line is the state: " " in sync, "-" not
	// initialised, "+" at another commit, "U" merge conflict. It is not trimmed.
	for _, line := range strings.Split(status, "\n") {
		if line != "" && line[0] != ' ' {
			return fmt.Errorf("submodule is not at its recorded commit: %s", strings.TrimSpace(line))
		}
	}
	return nil
}

// gitTimeout is how long git gets to stop after the context is cancelled before
// its output pipes are closed. Helper processes such as git-remote-https can
// outlive the git process that started them.
const gitTimeout = 10 * time.Second

// runGit runs git in dir and returns its standard output. Standard error goes
// into the returned error. autocrlf is set on every command so submodule
// checkouts do not depend on a configuration file either.
func runGit(ctx context.Context, git, dir string, env []string, args ...string) (string, error) {
	cmd := exec.CommandContext(ctx, git, append([]string{"-c", "core.autocrlf=false"}, args...)...)
	cmd.Dir = dir
	// A credential prompt would wait for input that never comes.
	cmd.Env = append(slices.Clone(env), "GIT_TERMINAL_PROMPT=0")
	cmd.WaitDelay = gitTimeout
	var stdout, stderr bytes.Buffer
	cmd.Stdout = &stdout
	cmd.Stderr = &stderr
	if err := cmd.Run(); err != nil {
		if ctx.Err() != nil {
			return "", ctx.Err()
		}
		// The arguments are not repeated: the URL of a repository can hold a token.
		verb := args[0]
		if verb == "submodule" || verb == "remote" {
			verb += " " + args[1]
		}
		return "", fmt.Errorf("git %s failed: %w\n%s", verb, err, tail(stderr.String(), 2000))
	}
	return stdout.String(), nil
}

// tail returns the last n bytes of s without a partial line at the start.
func tail(s string, n int) string {
	s = strings.TrimSpace(s)
	if len(s) <= n {
		return s
	}
	s = s[len(s)-n:]
	if i := strings.IndexByte(s, '\n'); i >= 0 {
		s = s[i+1:]
	}
	return s
}

// CheckTargets compares the title_id, eboot_bin and pup values of the
// config/target.json in dest with the ones built into the launcher. The files
// are compared by value, so line endings and key order do not matter.
func CheckTargets(dest string, embedded []pins.Target) error {
	data, err := os.ReadFile(filepath.Join(dest, "config", "target.json"))
	if err != nil {
		return fmt.Errorf("read the source's target.json: %w", err)
	}
	got, err := pins.ParseTargets(data)
	if err != nil {
		return fmt.Errorf("source: %w", err)
	}
	var diffs []string
	if gotIDs, wantIDs := pins.TitleIDs(got), pins.TitleIDs(embedded); gotIDs != wantIDs {
		diffs = append(diffs, fmt.Sprintf("the title_id values are %s, the launcher expects %s", gotIDs, wantIDs))
	} else {
		for i, want := range embedded {
			diffs = comparePin(diffs, want.TitleID+" eboot_bin", got[i].EbootBin, want.EbootBin)
		}
		diffs = comparePin(diffs, "pup", got[0].Pup, embedded[0].Pup)
	}
	if len(diffs) > 0 {
		return fmt.Errorf("the source's config/target.json differs from the one built into the launcher: %s",
			strings.Join(diffs, "; "))
	}
	return nil
}

func comparePin(diffs []string, key string, got, want pins.FilePin) []string {
	if got.Size != want.Size {
		diffs = append(diffs, fmt.Sprintf("%s.size is %d, the launcher expects %d", key, got.Size, want.Size))
	}
	if got.SHA256 != want.SHA256 {
		diffs = append(diffs, fmt.Sprintf("%s.sha256 is %s, the launcher expects %s", key, got.SHA256, want.SHA256))
	}
	return diffs
}
