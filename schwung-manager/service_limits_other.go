//go:build !linux

// schwung-manager/service_limits_other.go
//
// The service limits are Linux calls. Elsewhere (a Mac running the tests) a
// service starts without them, and the command line comes from ps.
package main

import (
	"os"
	"os/exec"
	"strconv"
	"strings"
	"syscall"
)

func selfExecutable() string {
	p, err := os.Executable()
	if err != nil {
		return os.Args[0]
	}
	return p
}

func applyOwnServiceLimits() error { return nil }

// processIdentity asks ps for the start time and state, and the kernel for
// the session and group.
func processIdentity(pid int) (procIdentity, bool) {
	out, err := exec.Command("ps", "-o", "lstart=,stat=", "-p", strconv.Itoa(pid)).Output()
	if err != nil {
		return procIdentity{}, false
	}
	f := strings.Fields(string(out))
	if len(f) < 6 {
		return procIdentity{}, false
	}
	pgid, err1 := syscall.Getpgid(pid)
	sid, err2 := syscall.Getsid(pid)
	if err1 != nil || err2 != nil {
		return procIdentity{}, false
	}
	return procIdentity{start: strings.Join(f[:5], " "), sid: sid, pgid: pgid,
		zombie: strings.HasPrefix(f[5], "Z")}, true
}

// processBelongsToService cannot read another process's environment here;
// the start-time and session checks are all there is.
func processBelongsToService(pid int, id string, uid uint32) bool { return true }

// waitExitNoReap is Linux only; here the caller reaps first.
func waitExitNoReap(pid int) (clean, ok bool) { return false, false }

// groupHasOthers: here the leader has already been reaped, so any member left
// is another process.
func groupHasOthers(pgid int) bool { return killGroup(pgid, 0) == nil }
