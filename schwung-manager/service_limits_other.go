//go:build !linux

// schwung-manager/service_limits_other.go
//
// The service limits are Linux calls. Elsewhere (a Mac running the tests) a
// service starts without them, and the command line comes from ps.
package main

import (
	"os/exec"
	"strconv"
	"strings"
)

func startWithServiceLimits(cmd *exec.Cmd) (warn, err error) {
	return nil, cmd.Start()
}

func processCmdline(pid int) string {
	out, err := exec.Command("ps", "-o", "command=", "-p", strconv.Itoa(pid)).Output()
	if err != nil {
		return ""
	}
	s := strings.TrimSpace(string(out))
	if strings.Contains(s, "<defunct>") {
		return ""
	}
	return s
}
