// schwung-manager/service_helper.go
package main

import (
	"fmt"
	"os"
	"os/exec"
	"runtime"
	"syscall"
)

// serviceHelperArg makes the manager binary act as a service launcher:
//
//	schwung-manager __schwung-service-exec <exec>
//
// The launcher applies the service limits to itself and then execs the
// service in its place, so the service starts with them and nothing in the
// manager is ever touched.
//
// The alternative, setting the limits on a locked manager thread and forking
// from it, depends on the Go runtime throwing that thread away afterwards.
// It does, except for the main thread, which it parks with the limits still
// on; the limits could also only be set after the fork, leaving a window.
// Here the limits (including the rlimits, which are per process) are set by
// the process that becomes the service, before its first instruction.
const serviceHelperArg = "__schwung-service-exec"

func init() {
	if len(os.Args) == 3 && os.Args[1] == serviceHelperArg {
		runServiceHelper(os.Args[2]) // does not return
	}
}

func runServiceHelper(execPath string) {
	// init runs on the main thread, but say so: the limits below are set on
	// this thread, and exec keeps only this thread.
	runtime.LockOSThread()
	if err := applyOwnServiceLimits(); err != nil {
		fmt.Fprintf(os.Stderr, "[schwung-manager] service limits not fully applied: %v\n", err)
	}
	err := syscall.Exec(execPath, []string{execPath}, os.Environ())
	fmt.Fprintf(os.Stderr, "[schwung-manager] exec %s: %v\n", execPath, err)
	os.Exit(127)
}

// serviceCommand builds the command that starts a service through the
// launcher.
func serviceCommand(execAbs string) *exec.Cmd {
	cmd := exec.Command(selfExecutable(), serviceHelperArg, execAbs)
	return cmd
}
