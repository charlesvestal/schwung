// schwung-manager/service_log.go
package main

import (
	"bufio"
	"bytes"
	"io"
	"os"
	"strings"
	"sync"
)

const (
	serviceLogMax  = 1 << 20   // trim when a log passes 1 MB
	serviceLogKeep = 256 << 10 // to its last 256 KB
)

var trimMu sync.Mutex

// trimServiceLog cuts a log to its last `keep` bytes once it is over `max`.
//
// The cut is done IN PLACE (copy the tail to the start, then truncate), not by
// writing a new file and renaming it: the running service holds the log open
// with O_APPEND, and a rename would leave it writing into the old, unlinked
// file. Lines written between the read and the truncate are lost, which is
// acceptable for a log. The kept part starts at a line boundary.
//
// trimMu serialises trims: a trim at service start and the minute trimmer
// could otherwise both read the old size, and the second would cut the log
// to nothing.
func trimServiceLog(path string, max, keep int64) error {
	trimMu.Lock()
	defer trimMu.Unlock()
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return err
	}
	size := info.Size()
	if size <= max {
		return nil
	}
	tail := make([]byte, keep)
	n, err := f.ReadAt(tail, size-keep)
	if err != nil && err != io.EOF {
		return err
	}
	tail = tail[:n]
	if i := bytes.IndexByte(tail, '\n'); i >= 0 && i+1 < len(tail) {
		tail = tail[i+1:]
	}
	if _, err := f.WriteAt(tail, 0); err != nil {
		return err
	}
	return f.Truncate(int64(len(tail)))
}

// tailLines returns up to the last n lines of a file, reading at most the last
// 64 KB of it.
func tailLines(path string, n int) []string {
	f, err := os.Open(path)
	if err != nil {
		return nil
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return nil
	}
	const window = 64 << 10
	start := int64(0)
	if info.Size() > window {
		start = info.Size() - window
	}
	if _, err := f.Seek(start, io.SeekStart); err != nil {
		return nil
	}
	var lines []string
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 0, 64<<10), window)
	first := start > 0
	for sc.Scan() {
		if first { // a partial line at the window's edge
			first = false
			continue
		}
		lines = append(lines, strings.TrimRight(sc.Text(), "\r"))
		if len(lines) > n {
			lines = lines[1:]
		}
	}
	return lines
}
