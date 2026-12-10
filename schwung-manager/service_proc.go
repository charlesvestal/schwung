// schwung-manager/service_proc.go
package main

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// procIdentity is what tells one process from another that later got the
// same pid: its start time, plus its session and group, which a service leads.
type procIdentity struct {
	start  string // opaque; compared for equality only
	sid    int
	pgid   int
	zombie bool
}

// writeServicePIDFile records a service's pid and start time:
//
//	<pid>
//	<start time>
func writeServicePIDFile(path string, pid int) error {
	id, ok := processIdentity(pid)
	if !ok {
		return fmt.Errorf("process %d is gone", pid)
	}
	// A temp file renamed over the path: a symlink there is replaced, never
	// written through.
	tmp, err := os.CreateTemp(filepath.Dir(path), ".pid.*")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name()) // no-op once renamed
	if _, err := tmp.WriteString(strconv.Itoa(pid) + "\n" + id.start + "\n"); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Chmod(0o644); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(tmp.Name(), path)
}

// readServicePIDFile reads what writeServicePIDFile wrote. A file without a
// start time (or anything else) is not usable.
func readServicePIDFile(path string) (pid int, start string, ok bool) {
	f, err := openServiceFile(path, os.O_RDONLY, 0)
	if err != nil {
		return 0, "", false
	}
	defer f.Close()
	raw, err := io.ReadAll(io.LimitReader(f, 256))
	if err != nil {
		return 0, "", false
	}
	lines := strings.Split(strings.TrimSpace(string(raw)), "\n")
	if len(lines) != 2 {
		return 0, "", false
	}
	pid, err = strconv.Atoi(strings.TrimSpace(lines[0]))
	start = strings.TrimSpace(lines[1])
	if err != nil || pid <= 1 || start == "" {
		return 0, "", false
	}
	return pid, start, true
}

// isServiceProcess reports whether pid is still the process that was started
// at `start` and still leads its own session and group, as every service
// does. It does not look at the command line: a service that execs its
// daemon changes it, and a path in a command line also matches an editor or
// a backup copy.
func isServiceProcess(pid int, start string) bool {
	if pid <= 1 {
		return false
	}
	id, ok := processIdentity(pid)
	return ok && !id.zombie && id.start == start && id.sid == pid && id.pgid == pid
}
