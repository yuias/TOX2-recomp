package build

import (
	"io"
	"regexp"
	"strconv"
	"strings"
)

// ninjaStatus is the NINJA_STATUS format: finished and total edges of the build.
const ninjaStatus = "[%f/%t] "

// ninjaStatusLine matches what ninjaStatus makes ninja print at the start of a line.
var ninjaStatusLine = regexp.MustCompile(`^\[(\d+)/(\d+)\] `)

// parseNinjaStatus reads the "[done/total] " prefix that NINJA_STATUS makes
// ninja print.
func parseNinjaStatus(line string) (done, total int, ok bool) {
	m := ninjaStatusLine.FindStringSubmatch(line)
	if m == nil {
		return 0, 0, false
	}
	done, err1 := strconv.Atoi(m[1])
	total, err2 := strconv.Atoi(m[2])
	if err1 != nil || err2 != nil {
		return 0, 0, false
	}
	return done, total, true
}

const (
	// tailLines is the number of output lines in the error of a failed command.
	tailLines = 40
	// maxLineLength bounds the memory of one stored line. Ninja prints the whole
	// command line of a failed edge, which can be very long.
	maxLineLength = 4096
)

// lineSink splits the output of a command into lines. It writes everything to
// the log, keeps the last tailLines lines for the error message, and passes each
// line to onLine. Its Write is called from one goroutine at a time, because the
// command's two output streams share one pipe.
type lineSink struct {
	log    io.Writer
	onLine func(line string)

	partial []byte
	tail    [tailLines]string
	count   int // lines seen
}

func (s *lineSink) Write(b []byte) (int, error) {
	n, err := s.log.Write(b)
	for _, c := range b[:n] {
		if c == '\n' {
			s.endLine()
		} else if len(s.partial) < maxLineLength {
			s.partial = append(s.partial, c)
		}
	}
	return n, err
}

// flush ends the last line of an output that has no final newline.
func (s *lineSink) flush() {
	if len(s.partial) > 0 {
		s.endLine()
	}
}

func (s *lineSink) endLine() {
	line := strings.TrimSuffix(string(s.partial), "\r")
	s.partial = s.partial[:0]
	s.tail[s.count%tailLines] = line
	s.count++
	if s.onLine != nil {
		s.onLine(line)
	}
}

// lastLines returns the last tailLines lines, oldest first.
func (s *lineSink) lastLines() string {
	first := max(s.count-tailLines, 0)
	lines := make([]string, 0, s.count-first)
	for i := first; i < s.count; i++ {
		lines = append(lines, s.tail[i%tailLines])
	}
	return strings.Join(lines, "\n")
}
