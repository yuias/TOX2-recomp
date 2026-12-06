//go:build !windows

package ui

func platformPickFolder(title string) (string, error) { return "", ErrNoDialog }

func platformPickFile(title string, filter [][2]string) (string, error) { return "", ErrNoDialog }
