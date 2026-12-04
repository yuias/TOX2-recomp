//go:build !windows

package build

import "os/exec"

// job has no counterpart outside Windows yet; commands run as plain child
// processes and a cancel ends only the command itself.
type job struct{}

func newJob() (*job, error) { return &job{}, nil }

func (j *job) start(cmd *exec.Cmd) error { return cmd.Start() }

func (j *job) kill(cmd *exec.Cmd) error { return cmd.Process.Kill() }

func (j *job) close() {}
