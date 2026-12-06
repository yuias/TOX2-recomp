package workdir

import (
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"slices"
	"sync"
)

// stateFile is the content of state.json.
type stateFile struct {
	LauncherCommit string   `json:"launcher_commit"`
	EbootSHA256    string   `json:"eboot_sha256"`
	Done           []string `json:"done"`
}

// State records which steps of a run are finished, so that a re-run after a
// failure skips them. A recorded step says nothing about its outputs: the
// caller checks that they still exist before it skips the step. It is safe for
// concurrent use.
type State struct {
	mu   sync.Mutex
	path string
	data stateFile
}

// LoadState reads state.json. The recorded steps are kept only when the file
// was written by the same launcher commit for the same EBOOT.BIN; otherwise
// (or when the file is missing or unreadable) the state starts empty. Steps are
// a cache of work whose results are verified again, so discarding a damaged
// file costs time but never correctness. Nothing is written until MarkDone.
func (d Dir) LoadState(commit, ebootSHA string) (*State, error) {
	s := &State{path: d.statePath(), data: stateFile{LauncherCommit: commit, EbootSHA256: ebootSHA, Done: []string{}}}
	raw, err := os.ReadFile(s.path)
	if errors.Is(err, fs.ErrNotExist) {
		return s, nil
	}
	if err != nil {
		return nil, fmt.Errorf("read %s: %w", s.path, err)
	}
	var old stateFile
	if json.Unmarshal(raw, &old) == nil && old.LauncherCommit == commit && old.EbootSHA256 == ebootSHA {
		s.data.Done = old.Done
	}
	return s, nil
}

// Done reports whether step is recorded as finished.
func (s *State) Done(step string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return slices.Contains(s.data.Done, step)
}

// MarkDone records step as finished and saves the file. A failed save leaves
// the step unrecorded.
func (s *State) MarkDone(step string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if slices.Contains(s.data.Done, step) {
		return nil
	}
	next := s.data
	next.Done = append(slices.Clone(s.data.Done), step)
	raw, err := json.MarshalIndent(next, "", "  ")
	if err != nil {
		return fmt.Errorf("encode state: %w", err)
	}
	// A temporary file and a rename keep the previous state intact when the
	// write is interrupted.
	tmp := s.path + ".tmp"
	if err := os.WriteFile(tmp, append(raw, '\n'), 0o666); err != nil {
		return fmt.Errorf("write state: %w", err)
	}
	if err := os.Rename(tmp, s.path); err != nil {
		os.Remove(tmp)
		return fmt.Errorf("write state: %w", err)
	}
	s.data = next
	return nil
}
