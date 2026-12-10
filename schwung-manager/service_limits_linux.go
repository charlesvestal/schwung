//go:build linux

// schwung-manager/service_limits_linux.go
package main

import (
	"errors"
	"fmt"
	"os"
	"os/exec"
	"runtime"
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

// startWithServiceLimits starts cmd with the service limits already in place.
//
// Linux keeps nice, CPU affinity, I/O priority and scheduling policy per
// THREAD, and a child inherits them from the thread that forked it. So the
// limits are set on a locked OS thread, the child is forked from that thread,
// and the goroutine then exits while still locked, which makes the Go runtime
// throw the thread away instead of reusing it for the manager's own work.
// Setting them only after Start would leave a window in which the service
// could fork children that escape them.
//
// The same limits are applied to the started pid afterwards as well; that is
// cheap and covers a kernel that refused one of the thread calls.
func startWithServiceLimits(cmd *exec.Cmd) (warn, err error) {
	type result struct{ warn, err error }
	ch := make(chan result, 1)
	go func() {
		runtime.LockOSThread()
		// No UnlockOSThread: this thread now carries the service limits.
		tid := syscall.Gettid()
		w := applyServiceLimits(tid)
		e := cmd.Start()
		ch <- result{w, e}
	}()
	res := <-ch
	if res.err != nil {
		return res.warn, res.err
	}
	if w := applyServiceLimits(cmd.Process.Pid); w != nil {
		res.warn = errors.Join(res.warn, w)
	}
	return res.warn, nil
}

// applyServiceLimits sets normal scheduling, nice 10, cores 0-2 and idle I/O
// priority on one task (a pid or a tid). Returns every failure joined.
func applyServiceLimits(tid int) error {
	var errs []error
	// Normal scheduling, never realtime: whatever the manager was started
	// with, the service gets SCHED_OTHER.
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

// processCmdline returns a process's command line with arguments separated by
// spaces, or "" if it cannot be read (gone, or a zombie).
func processCmdline(pid int) string {
	raw, err := os.ReadFile(fmt.Sprintf("/proc/%d/cmdline", pid))
	if err != nil {
		return ""
	}
	return strings.TrimSpace(strings.ReplaceAll(string(raw), "\x00", " "))
}
