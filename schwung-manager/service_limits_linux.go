//go:build linux

// schwung-manager/service_limits_linux.go
package main

import (
	"errors"
	"fmt"
	"io"
	"os"
	"strconv"
	"strings"
	"syscall"
	"unsafe"
)

const (
	serviceNice        = 10
	serviceCPUMask     = 0b0111 // cores 0-2; core 3 runs the audio callback
	ioprioClassIdle    = 3
	ioprioClassShift   = 13
	ioprioWhoProcess   = 1
	serviceIOPrioValue = ioprioClassIdle << ioprioClassShift
)

// selfExecutable is the manager binary. /proc/self/exe still works after an
// upgrade has replaced the file on disk.
func selfExecutable() string { return "/proc/self/exe" }

// Not in package syscall for every arch; the numbers are the same on arm64
// and amd64.
const (
	rlimitNice   = 13
	rlimitRTPrio = 14
)

// applyOwnServiceLimits is run by the service launcher on itself, just before
// it execs the service: normal scheduling, nice 10, cores 0-2, idle I/O, the
// highest OOM score, and
// rlimits that keep it there. RLIMIT_NICE at most 10 means it can never go
// below nice 10, and RLIMIT_RTPRIO 0 means it can never make itself realtime (the
// service runs as ableton, without CAP_SYS_NICE, so both bind). CPU affinity
// has no such limit: a service could move itself to core 3, and nothing short
// of cgroups stops it.
func applyOwnServiceLimits() error {
	errs := []error{applyServiceLimits(syscall.Gettid())}
	// If memory runs out, the kernel kills a service before anything else,
	// Move included. Raising one's own score needs no privilege.
	if err := os.WriteFile("/proc/self/oom_score_adj", []byte("1000"), 0); err != nil {
		errs = append(errs, fmt.Errorf("oom_score_adj: %w", err))
	}
	if err := lowerRlimit(rlimitNice, 20-serviceNice); err != nil {
		errs = append(errs, fmt.Errorf("RLIMIT_NICE: %w", err))
	}
	if err := lowerRlimit(rlimitRTPrio, 0); err != nil {
		errs = append(errs, fmt.Errorf("RLIMIT_RTPRIO: %w", err))
	}
	return errors.Join(errs...)
}

// lowerRlimit caps a limit at max, never raising it: an unprivileged process
// may lower its hard limit but not raise it, and the default RLIMIT_NICE of 0
// is already stricter than 10.
func lowerRlimit(resource int, max uint64) error {
	var r syscall.Rlimit
	if err := syscall.Getrlimit(resource, &r); err != nil {
		return err
	}
	r.Max = min(r.Max, max)
	r.Cur = min(r.Cur, r.Max)
	return syscall.Setrlimit(resource, &r)
}

// applyServiceLimits sets normal scheduling, nice 10, cores 0-2 and idle I/O
// priority on one task. Returns every failure joined.
func applyServiceLimits(tid int) error {
	var errs []error
	// Normal scheduling, never realtime, whatever the manager runs at.
	param := struct{ prio int32 }{0}
	if _, _, e := syscall.RawSyscall(syscall.SYS_SCHED_SETSCHEDULER,
		uintptr(tid), schedOther, uintptr(unsafe.Pointer(&param))); e != 0 {
		errs = append(errs, fmt.Errorf("sched_setscheduler: %w", e))
	}
	if err := syscall.Setpriority(syscall.PRIO_PROCESS, tid, serviceNice); err != nil {
		errs = append(errs, fmt.Errorf("setpriority: %w", err))
	}
	mask := uint64(serviceCPUMask)
	if _, _, e := syscall.RawSyscall(syscall.SYS_SCHED_SETAFFINITY,
		uintptr(tid), unsafe.Sizeof(mask), uintptr(unsafe.Pointer(&mask))); e != 0 {
		errs = append(errs, fmt.Errorf("sched_setaffinity: %w", e))
	}
	if _, _, e := syscall.RawSyscall(syscall.SYS_IOPRIO_SET,
		ioprioWhoProcess, uintptr(tid), serviceIOPrioValue); e != 0 {
		errs = append(errs, fmt.Errorf("ioprio_set: %w", e))
	}
	return errors.Join(errs...)
}

// processIdentity reads /proc/<pid>/stat: state (field 3), process group
// (5), session (6) and start time in clock ticks since boot (22).
func processIdentity(pid int) (procIdentity, bool) {
	raw, err := os.ReadFile(fmt.Sprintf("/proc/%d/stat", pid))
	if err != nil {
		return procIdentity{}, false
	}
	s := string(raw)
	i := strings.LastIndexByte(s, ')')
	if i < 0 || i+2 > len(s) {
		return procIdentity{}, false
	}
	f := strings.Fields(s[i+2:]) // f[0] is field 3
	if len(f) < 20 {
		return procIdentity{}, false
	}
	pgid, _ := strconv.Atoi(f[2])
	sid, _ := strconv.Atoi(f[3])
	return procIdentity{start: f[19], sid: sid, pgid: pgid, zombie: f[0] == "Z" || f[0] == "X"}, true
}

// environMax caps how much of /proc/<pid>/environ is read.
const environMax = 64 << 10

// processBelongsToService reports whether pid runs as uid and was started as
// service id: its environment, as it was at exec, holds SCHWUNG_MODULE_ID=id,
// which only the manager's launcher sets. Checked before adopting or
// signalling any process the manager did not start itself, so a pid file
// cannot point the manager at someone else's process.
func processBelongsToService(pid int, id string, uid uint32) bool {
	status, err := os.ReadFile(fmt.Sprintf("/proc/%d/status", pid))
	if err != nil {
		return false
	}
	owned := false
	for _, line := range strings.Split(string(status), "\n") {
		if f := strings.Fields(line); len(f) >= 2 && f[0] == "Uid:" {
			owned = f[1] == strconv.FormatUint(uint64(uid), 10)
		}
	}
	if !owned {
		return false
	}
	f, err := os.Open(fmt.Sprintf("/proc/%d/environ", pid))
	if err != nil {
		return false
	}
	defer f.Close()
	buf := make([]byte, environMax)
	n, _ := io.ReadFull(f, buf)
	want := "SCHWUNG_MODULE_ID=" + id
	for _, kv := range strings.Split(string(buf[:n]), "\x00") {
		if kv == want {
			return true
		}
	}
	return false
}

// waitExitNoReap blocks until pid (a child of this process) exits, without
// reaping it, and reports whether it exited with code 0. ok is false if the
// call failed; the caller then reaps it the usual way.
func waitExitNoReap(pid int) (clean, ok bool) {
	const (
		pPID      = 1
		wNoWait   = 0x01000000
		cldExited = 1
	)
	var info [128]byte // siginfo_t
	for {
		_, _, e := syscall.Syscall6(syscall.SYS_WAITID, pPID, uintptr(pid),
			uintptr(unsafe.Pointer(&info[0])), syscall.WEXITED|wNoWait, 0, 0)
		if e == syscall.EINTR {
			continue
		}
		if e != 0 {
			return false, false
		}
		break
	}
	code := *(*int32)(unsafe.Pointer(&info[8]))    // si_code
	status := *(*int32)(unsafe.Pointer(&info[24])) // si_status
	return code == cldExited && status == 0, true
}

// groupHasOthers reports whether process group pgid has a live member other
// than its leader. The leader may be an unreaped zombie, which still counts
// as a member for kill(-pgid, 0), so /proc is read instead.
func groupHasOthers(pgid int) bool {
	dirs, err := os.ReadDir("/proc")
	if err != nil {
		return killGroup(pgid, 0) == nil
	}
	for _, d := range dirs {
		pid, err := strconv.Atoi(d.Name())
		if err != nil || pid == pgid {
			continue
		}
		id, ok := processIdentity(pid)
		if ok && !id.zombie && id.pgid == pgid {
			return true
		}
	}
	return false
}
