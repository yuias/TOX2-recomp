package source

import (
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"tox2-recomp/tools/launcher/internal/pins"
	"tox2-recomp/tools/launcher/internal/toolchain"
	"tox2-recomp/tools/launcher/internal/workdir"
)

const targetJSON = `{
  "targets": [{
    "title_id": "BLJS10188",
    "eboot_bin": {"size": 100, "sha256": "d0f551ee674db4edb632c23a77bea0f31b611c9fd8d84d473f2367adf06d5d74"}
  }],
  "pup": {"firmware": "4.93", "size": 200, "sha256": "158471fd834f8ea8036136b6aab43cd86c7ba73d79ca30e0af3c0fe0001cf365"}
}
`

func embeddedTargets(t *testing.T) []pins.Target {
	t.Helper()
	targets, err := pins.ParseTargets([]byte(targetJSON))
	if err != nil {
		t.Fatal(err)
	}
	return targets
}

// gitEnv finds the system git and returns it with the environment the launcher
// gives its children. The global configuration allows file:// style local
// submodule URLs, which git refuses by default, and names a committer.
func gitEnv(t *testing.T) (git string, env []string) {
	t.Helper()
	git, err := exec.LookPath("git")
	if err != nil {
		t.Skip("git is not installed")
	}
	git, err = filepath.Abs(git)
	if err != nil {
		t.Fatal(err)
	}
	d := workdir.Dir{Root: t.TempDir()}
	if err := d.Prepare(); err != nil {
		t.Fatal(err)
	}
	config := "[protocol \"file\"]\n\tallow = always\n[user]\n\tname = test\n\temail = test@example.invalid\n" +
		"[init]\n\tdefaultBranch = main\n[commit]\n\tgpgsign = false\n"
	if err := os.WriteFile(d.GitConfig(), []byte(config), 0o666); err != nil {
		t.Fatal(err)
	}
	env = toolchain.ChildEnv(d, toolchain.Paths(d), nil)
	// The system git runs its shell-script commands (submodule) through sh found
	// on PATH. The launcher's PATH holds MinGit, which finds its own shell, so the
	// test keeps the machine's PATH instead. The later entry wins.
	return git, append(env, "PATH="+os.Getenv("PATH"))
}

func mustGit(t *testing.T, git string, env []string, dir string, args ...string) string {
	t.Helper()
	out, err := runGit(context.Background(), git, dir, env, args...)
	if err != nil {
		t.Fatal(err)
	}
	return strings.TrimSpace(out)
}

func writeFile(t *testing.T, path, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o777); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(content), 0o666); err != nil {
		t.Fatal(err)
	}
}

// makeRepos creates a submodule repository and a bare repository whose head
// commit records it, and returns the bare repository and a function that adds
// another commit to it.
func makeRepos(t *testing.T, git string, env []string) (bare string, advance func() string) {
	t.Helper()
	root := t.TempDir()
	sub := filepath.Join(root, "sub")
	main := filepath.Join(root, "main")
	bare = filepath.Join(root, "bare.git")
	for _, dir := range []string{sub, main} {
		if err := os.MkdirAll(dir, 0o777); err != nil {
			t.Fatal(err)
		}
		mustGit(t, git, env, dir, "init", "--quiet")
	}
	writeFile(t, filepath.Join(sub, "LICENSE.txt"), "sub licence\n")
	mustGit(t, git, env, sub, "add", ".")
	mustGit(t, git, env, sub, "commit", "--quiet", "-m", "sub")

	writeFile(t, filepath.Join(main, "config", "target.json"), targetJSON)
	mustGit(t, git, env, main, "submodule", "add", "--quiet", "--", sub, "externals/sub")
	mustGit(t, git, env, main, "add", ".")
	mustGit(t, git, env, main, "commit", "--quiet", "-m", "main")
	mustGit(t, git, env, root, "clone", "--quiet", "--bare", "--", main, bare)

	n := 0
	advance = func() string {
		n++
		writeFile(t, filepath.Join(main, "extra.txt"), strings.Repeat("x", n))
		mustGit(t, git, env, main, "add", ".")
		mustGit(t, git, env, main, "commit", "--quiet", "-m", "more")
		mustGit(t, git, env, main, "push", "--quiet", bare, "HEAD:refs/heads/main")
		return mustGit(t, git, env, main, "rev-parse", "HEAD")
	}
	return bare, advance
}

func TestCheckoutLocalRepo(t *testing.T) {
	git, env := gitEnv(t)
	bare, advance := makeRepos(t, git, env)
	commit := mustGit(t, git, env, bare, "rev-parse", "HEAD")
	dest := filepath.Join(t.TempDir(), "src")

	if err := Checkout(context.Background(), git, bare, commit, dest, env); err != nil {
		t.Fatal(err)
	}
	if got := mustGit(t, git, env, dest, "rev-parse", "HEAD"); got != commit {
		t.Errorf("HEAD is %s, want %s", got, commit)
	}
	if got := mustGit(t, git, env, dest, "config", "--local", "core.autocrlf"); got != "false" {
		t.Errorf("core.autocrlf in the clone's config is %q, want false", got)
	}
	if got := mustGit(t, git, env, dest, "rev-parse", "--is-shallow-repository"); got != "true" {
		t.Errorf("the checkout is not shallow")
	}
	licence, err := os.ReadFile(filepath.Join(dest, "externals", "sub", "LICENSE.txt"))
	if err != nil || string(licence) != "sub licence\n" {
		t.Errorf("submodule file: %q, %v", licence, err)
	}
	if err := CheckTargets(dest, embeddedTargets(t)); err != nil {
		t.Errorf("CheckTargets: %v", err)
	}

	// A second call at the same commit keeps the tree: the repository path is
	// gone, so any fetch would fail, and the untracked marker would be deleted.
	writeFile(t, filepath.Join(dest, "build", "marker.txt"), "kept")
	if err := Checkout(context.Background(), git, filepath.Join(dest, "no-such-repo"), commit, dest, env); err != nil {
		t.Fatalf("re-run at the same commit: %v", err)
	}
	if _, err := os.Stat(filepath.Join(dest, "build", "marker.txt")); err != nil {
		t.Errorf("re-run at the same commit replaced the checkout: %v", err)
	}

	// Another commit replaces the old tree, including its read-only pack files.
	next := advance()
	if err := Checkout(context.Background(), git, bare, next, dest, env); err != nil {
		t.Fatalf("checkout of a newer commit: %v", err)
	}
	if got := mustGit(t, git, env, dest, "rev-parse", "HEAD"); got != next {
		t.Errorf("HEAD is %s, want %s", got, next)
	}
	if _, err := os.Stat(filepath.Join(dest, "build", "marker.txt")); !os.IsNotExist(err) {
		t.Errorf("the old checkout was not deleted: %v", err)
	}
	if _, err := os.Stat(filepath.Join(dest, "extra.txt")); err != nil {
		t.Errorf("new commit's file is missing: %v", err)
	}
}

func TestCheckoutRepairsUninitialisedSubmodule(t *testing.T) {
	git, env := gitEnv(t)
	bare, _ := makeRepos(t, git, env)
	commit := mustGit(t, git, env, bare, "rev-parse", "HEAD")
	dest := filepath.Join(t.TempDir(), "src")
	// A checkout whose submodule step never ran: HEAD is right, the submodule is
	// not initialised. It must be redone rather than reused.
	mustGit(t, git, env, filepath.Dir(dest), "clone", "--quiet", "--", bare, dest)
	writeFile(t, filepath.Join(dest, "stale.txt"), "x")

	if err := Checkout(context.Background(), git, bare, commit, dest, env); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(dest, "externals", "sub", "LICENSE.txt")); err != nil {
		t.Errorf("submodule was not initialised: %v", err)
	}
	if _, err := os.Stat(filepath.Join(dest, "stale.txt")); !os.IsNotExist(err) {
		t.Errorf("the incomplete checkout was reused: %v", err)
	}
}

func TestCheckoutRejectsOptionLikeInput(t *testing.T) {
	git, env := gitEnv(t)
	dest := filepath.Join(t.TempDir(), "src")
	good := strings.Repeat("a", 40)
	cases := []struct{ name, repo, commit string }{
		{"repo option", "--upload-pack=calc", good},
		{"repo single dash", "-x", good},
		{"empty repo", "", good},
		{"commit option", "https://example.invalid/r.git", "--upload-pack=calc"},
		{"commit dash", "https://example.invalid/r.git", "-" + strings.Repeat("a", 39)},
		{"abbreviated commit", "https://example.invalid/r.git", "abc1234"},
		{"branch name", "https://example.invalid/r.git", "main"},
		{"empty commit", "https://example.invalid/r.git", ""},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			if err := Checkout(context.Background(), git, c.repo, c.commit, dest, env); err == nil {
				t.Error("no error")
			}
			if _, err := os.Stat(dest); !os.IsNotExist(err) {
				t.Errorf("the checkout directory was touched: %v", err)
			}
		})
	}
}

func TestCheckoutMissingCommitFails(t *testing.T) {
	git, env := gitEnv(t)
	bare, _ := makeRepos(t, git, env)
	dest := filepath.Join(t.TempDir(), "src")
	err := Checkout(context.Background(), git, bare, strings.Repeat("a", 40), dest, env)
	if err == nil {
		t.Fatal("no error for a commit the repository does not have")
	}
	if !strings.Contains(err.Error(), "git fetch") {
		t.Errorf("error does not name the failing step: %v", err)
	}
}

func writeTarget(t *testing.T, content string) string {
	t.Helper()
	dest := t.TempDir()
	writeFile(t, filepath.Join(dest, "config", "target.json"), content)
	return dest
}

func TestTargetJSONMismatch(t *testing.T) {
	embedded := embeddedTargets(t)
	cases := []struct{ name, from, to, want string }{
		{"eboot size", `"size": 100`, `"size": 101`, "eboot_bin.size"},
		{"eboot hash", "d0f551ee", "d0f551ef", "eboot_bin.sha256"},
		{"pup size", `"size": 200`, `"size": 201`, "pup.size"},
		{"pup hash", "158471fd", "158471fe", "pup.sha256"},
		{"title id", "BLJS10188", "BLJS10189", "title_id"},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			dest := writeTarget(t, strings.Replace(targetJSON, c.from, c.to, 1))
			err := CheckTargets(dest, embedded)
			if err == nil || !strings.Contains(err.Error(), c.want) {
				t.Errorf("error %v does not mention %s", err, c.want)
			}
		})
	}
	if err := CheckTargets(t.TempDir(), embedded); err == nil {
		t.Error("no error for a missing target.json")
	}
	if err := CheckTargets(writeTarget(t, "{"), embedded); err == nil {
		t.Error("no error for an invalid target.json")
	}
}

func TestCRLFIgnored(t *testing.T) {
	crlf := strings.ReplaceAll(targetJSON, "\n", "\r\n")
	if err := CheckTargets(writeTarget(t, crlf), embeddedTargets(t)); err != nil {
		t.Errorf("CRLF copy rejected: %v", err)
	}
	// Extra keys and another key order are not differences either.
	reordered := `{"pup": {"sha256": "158471fd834f8ea8036136b6aab43cd86c7ba73d79ca30e0af3c0fe0001cf365", "size": 200},` +
		`"extra": 1, "targets": [{"extra": 1, ` +
		`"eboot_bin": {"size": 100, "sha256": "D0F551EE674DB4EDB632C23A77BEA0F31B611C9FD8D84D473F2367ADF06D5D74"}, ` +
		`"title_id": "BLJS10188"}]}`
	if err := CheckTargets(writeTarget(t, reordered), embeddedTargets(t)); err != nil {
		t.Errorf("reordered copy rejected: %v", err)
	}
}
