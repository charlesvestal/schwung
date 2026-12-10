//go:build linux

package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// startStranger starts a session leader that is not a service, and writes a
// pid file for service id naming it, with its real start time.
func startStranger(t *testing.T, base, id string) *exec.Cmd {
	t.Helper()
	c := exec.Command("sleep", "60")
	c.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	if err := c.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Process.Kill(); c.Wait() })
	os.MkdirAll(filepath.Join(base, "services"), 0o755)
	if err := writeServicePIDFile(filepath.Join(base, "services", id+".pid"), c.Process.Pid); err != nil {
		t.Fatal(err)
	}
	return c
}

// A pid file naming a process the manager did not start (any session leader
// the manager could signal) is neither adopted nor killed.
func TestServiceSpoofedPIDFileIsNotAdopted(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	plantServiceModule(t, base, "utilities", "spoof", `{"exec":"service.sh"}`,
		"#!/bin/sh\nwhile true; do sleep 0.05; done\n")
	enableRecord(t, base, "spoof")
	victim := startStranger(t, base, "spoof")
	m.StartAll()
	waitUntil(t, "own copy", 5*time.Second, func() bool { return m.stateOf("spoof") == svcRunning })
	if st, _ := m.runtimeStatus("spoof"); st.PID == victim.Process.Pid {
		t.Fatal("adopted a process the manager never started")
	}
	if err := m.Disable("spoof"); err != nil {
		t.Fatal(err)
	}
	if !processAlive(victim.Process.Pid) {
		t.Fatal("Disable killed a process the manager never started")
	}
}

// With no record, startup stops a still-running service that is not enabled,
// but not a stranger named by its pid file.
func TestServiceSpoofedPIDFileIsNotKilledAtStartup(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	plantServiceModule(t, base, "utilities", "spoof", `{"exec":"service.sh"}`, "#!/bin/sh\nexit 0\n")
	victim := startStranger(t, base, "spoof")
	m.StartAll()
	time.Sleep(700 * time.Millisecond)
	if !processAlive(victim.Process.Pid) {
		t.Fatal("startup killed a process the manager never started")
	}
}

// A real service from an earlier manager carries its id in its environment
// and is recognised.
func TestServiceOwnershipReadsEnvironment(t *testing.T) {
	c := exec.Command("sleep", "60")
	c.Env = []string{"PATH=/usr/bin:/bin", "SCHWUNG_MODULE_ID=mine"}
	if err := c.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Process.Kill(); c.Wait() })
	// Start can return while the kernel is still finishing the exec: the
	// process is already named `sleep` but /proc/<pid>/environ reads empty
	// (seen 2-4 times in 300 runs). Wait for the environment to be there.
	// A real service is checked long after it started, so this window only
	// matters to a test; an empty environment fails the check, which is the
	// safe direction.
	waitUntil(t, "sleep's environment", 2*time.Second, func() bool {
		env, err := os.ReadFile(fmt.Sprintf("/proc/%d/environ", c.Process.Pid))
		return err == nil && len(env) > 0
	})
	uid := uint32(os.Getuid())
	if !processBelongsToService(c.Process.Pid, "mine", uid) {
		t.Error("own service not recognised")
	}
	if processBelongsToService(c.Process.Pid, "min", uid) || processBelongsToService(c.Process.Pid, "mine2", uid) {
		t.Error("matched another id")
	}
	if processBelongsToService(c.Process.Pid, "mine", uid+1) {
		t.Error("matched another uid")
	}
	if processBelongsToService(os.Getpid(), "mine", uid) {
		t.Errorf("the test process (pid %d) was taken for a service", os.Getpid())
	}
	_ = fmt.Sprint
}

// After a run ends, the manager signals what is left of its group while the
// leader is still an unreaped zombie, so its pid (the group id) cannot have
// been given to another process yet.
func TestServiceGroupCleanupHappensBeforeReaping(t *testing.T) {
	m, base := newTestServiceManager(t, newSvcFakeClock())
	plantServiceModule(t, base, "utilities", "zomb", `{"exec":"service.sh"}`,
		"#!/bin/sh\nsleep 4949 &\nexit 1\n")
	states := make(chan string, 16)
	m.beforeReap = func(pid int) {
		raw, _ := os.ReadFile(fmt.Sprintf("/proc/%d/stat", pid))
		s := string(raw)
		if i := strings.LastIndexByte(s, ')'); i > 0 && i+2 < len(s) {
			states <- s[i+2 : i+3]
		} else {
			states <- "gone"
		}
	}
	if err := m.Start("zomb"); err != nil {
		t.Fatal(err)
	}
	select {
	case st := <-states:
		if st != "Z" {
			t.Fatalf("leader state at group cleanup = %q, want Z (exited, not reaped)", st)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("no group cleanup seen")
	}
}
