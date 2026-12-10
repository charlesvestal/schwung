//go:build linux

package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
)

// The limits are read back from the kernel for the service AND for a child it
// starts, which is what inheritance from the forking thread is for.
func TestServiceLimitsAppliedOnLinux(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	dir := plantServiceModule(t, base, "utilities", "limited", `{"exec":"service.sh"}`, `#!/bin/sh
sleep 30 &
echo $! > child.pid
while true; do sleep 0.05; done
`)
	if err := m.Start("limited"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "child started", 5*time.Second, func() bool {
		_, err := os.Stat(filepath.Join(dir, "child.pid"))
		return err == nil && m.stateOf("limited") == "running"
	})
	st, _ := m.runtimeStatus("limited")
	raw, _ := os.ReadFile(filepath.Join(dir, "child.pid"))
	child, _ := strconv.Atoi(strings.TrimSpace(string(raw)))

	for _, pid := range []int{st.PID, child} {
		t.Run(fmt.Sprint(pid), func(t *testing.T) {
			if pid <= 1 {
				t.Fatalf("pid %d", pid)
			}
			stat, err := os.ReadFile(fmt.Sprintf("/proc/%d/stat", pid))
			if err != nil {
				t.Fatal(err)
			}
			// Fields after the parenthesised comm: state is field 3, so
			// policy (41) and nice (19) are at offsets 38 and 16.
			rest := strings.Fields(string(stat[strings.LastIndexByte(string(stat), ')')+2:]))
			if nice := rest[16]; nice != "10" {
				t.Errorf("nice = %s, want 10", nice)
			}
			if policy := rest[38]; policy != "0" {
				t.Errorf("scheduling policy = %s, want 0 (SCHED_OTHER)", policy)
			}

			status, _ := os.ReadFile(fmt.Sprintf("/proc/%d/status", pid))
			var allowed string
			for _, line := range strings.Split(string(status), "\n") {
				if strings.HasPrefix(line, "Cpus_allowed_list:") {
					allowed = strings.TrimSpace(strings.TrimPrefix(line, "Cpus_allowed_list:"))
				}
			}
			// cores 0-2, or fewer on a smaller machine; never core 3 or above.
			switch allowed {
			case "0-2", "0-1", "0":
			default:
				t.Errorf("Cpus_allowed_list = %q, want within 0-2", allowed)
			}

			prio, _, e := syscall.RawSyscall(syscall.SYS_IOPRIO_GET, ioprioWhoProcess, uintptr(pid), 0)
			if e != 0 {
				t.Fatalf("ioprio_get: %v", e)
			}
			if class := prio >> ioprioClassShift; class != ioprioClassIdle {
				t.Errorf("I/O class = %d, want %d (idle)", class, ioprioClassIdle)
			}
		})
	}

	// The manager's own threads keep their normal priority.
	if self, _ := syscall.Getpriority(syscall.PRIO_PROCESS, 0); 20-self == serviceNice {
		t.Error("the manager itself was left at nice 10")
	}
}
