package build

import (
	"bytes"
	"context"
	"errors"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"golang.org/x/sys/windows"
)

// waitPID reads the PID that a fake tool wrote and waits for the file to exist.
func waitPID(t *testing.T, file string) uint32 {
	t.Helper()
	deadline := time.Now().Add(15 * time.Second)
	for time.Now().Before(deadline) {
		if b, err := os.ReadFile(file); err == nil {
			if pid, err := strconv.ParseUint(string(b), 10, 32); err == nil {
				return uint32(pid)
			}
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatal("the fake tool did not report a grandchild PID")
	return 0
}

// requireExits fails the test when the process is still running after a grace
// period.
func requireExits(t *testing.T, pid uint32) {
	t.Helper()
	h, err := windows.OpenProcess(windows.SYNCHRONIZE, false, pid)
	if err != nil {
		return // no such process any more
	}
	defer windows.CloseHandle(h)
	if ev, _ := windows.WaitForSingleObject(h, 10000); ev != windows.WAIT_OBJECT_0 {
		t.Errorf("process %d is still running", pid)
		if k, err := windows.OpenProcess(windows.PROCESS_TERMINATE, false, pid); err == nil {
			windows.TerminateProcess(k, 1)
			windows.CloseHandle(k)
		}
	}
}

// TestCancelEndsGrandchildren checks that cancelling a command ends the
// processes the command started, not only the command: that is what leaves no
// compiler running when the player presses Ctrl+C.
func TestCancelEndsGrandchildren(t *testing.T) {
	pidFile := filepath.Join(t.TempDir(), "pid")
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	go func() {
		done <- Run(ctx, []Command{fakeCommand(t, "x", "spawn")}, fakeEnv(fakePIDEnv+"="+pidFile), nil,
			&bytes.Buffer{}, &recordProgress{})
	}()
	pid := waitPID(t, pidFile)
	cancel()
	select {
	case err := <-done:
		if !errors.Is(err, context.Canceled) {
			t.Errorf("Run returned %v, want context.Canceled", err)
		}
	case <-time.After(20 * time.Second):
		t.Fatal("Run did not return after the cancel; the grandchild holds the output pipe")
	}
	requireExits(t, pid)
}

// TestJobEndsStragglers checks that a process left behind by a finished command
// does not outlive Run.
func TestJobEndsStragglers(t *testing.T) {
	pidFile := filepath.Join(t.TempDir(), "pid")
	err := Run(context.Background(), []Command{fakeCommand(t, "x", "straggler")}, fakeEnv(fakePIDEnv+"="+pidFile), nil,
		&bytes.Buffer{}, &recordProgress{})
	if err != nil {
		t.Fatal(err)
	}
	requireExits(t, waitPID(t, pidFile))
}
