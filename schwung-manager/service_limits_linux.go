//go:build linux

// schwung-manager/service_limits_linux.go
package main

import (
	"errors"
	"fmt"
	"os"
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

// applyOwnServiceLimits is run by the service launcher on itself, just before
// it execs the service: normal scheduling, nice 10, cores 0-2, idle I/O.
func applyOwnServiceLimits() error {
	return applyServiceLimits(syscall.Gettid())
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

// processCmdline returns a process's command line with arguments separated by
// spaces, or "" if it cannot be read (gone, or a zombie).
func processCmdline(pid int) string {
	raw, err := os.ReadFile(fmt.Sprintf("/proc/%d/cmdline", pid))
	if err != nil {
		return ""
	}
	return strings.TrimSpace(strings.ReplaceAll(string(raw), "\x00", " "))
}
