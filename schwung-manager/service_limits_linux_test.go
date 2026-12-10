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

			// The kernel's OOM killer takes a service before anything else.
			if adj, _ := os.ReadFile(fmt.Sprintf("/proc/%d/oom_score_adj", pid)); strings.TrimSpace(string(adj)) != "1000" {
				t.Errorf("oom_score_adj = %q, want 1000", strings.TrimSpace(string(adj)))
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

	// A service cannot make itself realtime or raise its priority again.
	limits, _ := os.ReadFile(fmt.Sprintf("/proc/%d/limits", st.PID))
	for _, want := range []string{"Max nice priority", "Max realtime priority"} {
		var line string
		for _, l := range strings.Split(string(limits), "\n") {
			if strings.HasPrefix(l, want) {
				line = l
			}
		}
		// At most 10 for nice (the default 0 is stricter), 0 for realtime.
		f := strings.Fields(strings.TrimPrefix(line, want))
		ceiling := 0
		if want == "Max nice priority" {
			ceiling = 20 - serviceNice
		}
		if len(f) < 2 {
			t.Fatalf("%s: %q", want, line)
		}
		for _, v := range f[:2] {
			n, err := strconv.Atoi(v)
			if err != nil || n > ceiling {
				t.Errorf("%s = %q, want both at most %d", want, line, ceiling)
			}
		}
	}
}

type taskLimits struct {
	nice, cpus string
	ioClass    uintptr
}

func readTaskLimits(t *testing.T, statPath, statusPath string, tid int) taskLimits {
	stat, err := os.ReadFile(statPath)
	if err != nil {
		return taskLimits{}
	}
	rest := strings.Fields(string(stat[strings.LastIndexByte(string(stat), ')')+2:]))
	status, _ := os.ReadFile(statusPath)
	var cpus string
	for _, l := range strings.Split(string(status), "\n") {
		if strings.HasPrefix(l, "Cpus_allowed_list:") {
			cpus = strings.TrimSpace(strings.TrimPrefix(l, "Cpus_allowed_list:"))
		}
	}
	prio, _, _ := syscall.RawSyscall(syscall.SYS_IOPRIO_GET, ioprioWhoProcess, uintptr(tid), 0)
	return taskLimits{nice: rest[16], cpus: cpus, ioClass: prio >> ioprioClassShift}
}

// processStartLimits is the main thread as the process started, read before
// any test runs (an earlier test could otherwise have changed it).
var processStartLimits = readTaskLimits(nil, "/proc/self/stat", "/proc/self/status", os.Getpid())

// Starting services never leaves a manager thread niced, pinned or at idle
// I/O priority. Every thread is checked against the process as it was before
// any service started.
func TestServiceStartsLeaveManagerThreadsAlone(t *testing.T) {
	before := processStartLimits
	m, base := newTestServiceManager(t, nil)
	for i := 0; i < 20; i++ {
		id := fmt.Sprintf("s%d", i)
		plantServiceModule(t, base, "utilities", id, `{"exec":"service.sh"}`, "#!/bin/sh\nexit 0\n")
		if err := m.Start(id); err != nil {
			t.Fatal(err)
		}
		waitUntil(t, "exited", 5*time.Second, func() bool { return m.stateOf(id) == "exited" })
	}
	tasks, _ := filepath.Glob("/proc/self/task/*")
	for _, tk := range tasks {
		tid, _ := strconv.Atoi(filepath.Base(tk))
		got := readTaskLimits(t, tk+"/stat", tk+"/status", tid)
		if got.nice == "" {
			continue // thread ended
		}
		if got.nice != before.nice || got.cpus != before.cpus || got.ioClass == ioprioClassIdle {
			t.Errorf("thread %d: nice %s cpus %s io class %d; process started at nice %s cpus %s",
				tid, got.nice, got.cpus, got.ioClass, before.nice, before.cpus)
		}
	}
}
