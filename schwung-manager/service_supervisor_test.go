package main

import (
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

// svcFakeClock fires every After at once and moves its time forward by the
// requested delay, so a backoff of minutes takes no real time. waits records
// each delay in order.
type svcFakeClock struct {
	mu    sync.Mutex
	now   time.Time
	waits []time.Duration
}

func newSvcFakeClock() *svcFakeClock { return &svcFakeClock{now: time.Unix(1_000_000, 0)} }

func (c *svcFakeClock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.now
}

func (c *svcFakeClock) After(d time.Duration) <-chan time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.waits = append(c.waits, d)
	c.now = c.now.Add(d)
	ch := make(chan time.Time, 1)
	ch <- c.now
	return ch
}

func (c *svcFakeClock) Advance(d time.Duration) {
	c.mu.Lock()
	c.now = c.now.Add(d)
	c.mu.Unlock()
}

func (c *svcFakeClock) Waits() []time.Duration {
	c.mu.Lock()
	defer c.mu.Unlock()
	return append([]time.Duration(nil), c.waits...)
}

func newTestServiceManager(t *testing.T, clk serviceClock) (*ServiceManager, string) {
	t.Helper()
	base := filepath.Join(t.TempDir(), "schwung")
	if err := os.MkdirAll(base, 0o755); err != nil {
		t.Fatal(err)
	}
	m := newTrackedServiceManager(t, base)
	if clk != nil {
		m.clock = clk
	}
	m.stopTimeout = 500 * time.Millisecond
	m.pollInterval = 50 * time.Millisecond
	return m, base
}

// newTrackedServiceManager makes a ServiceManager whose every started process
// group is killed when the test ends, pass or fail.
func newTrackedServiceManager(t *testing.T, base string) *ServiceManager {
	t.Helper()
	m := NewServiceManager(base, testLogger())
	var mu sync.Mutex
	var pids []int
	m.onSpawn = func(pid int) {
		mu.Lock()
		pids = append(pids, pid)
		mu.Unlock()
	}
	t.Cleanup(func() {
		m.stopAllForTest()
		mu.Lock()
		defer mu.Unlock()
		for _, pid := range pids {
			killGroup(pid, syscall.SIGKILL)
		}
	})
	return m
}

func waitUntil(t *testing.T, what string, timeout time.Duration, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if cond() {
			return
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Fatalf("timed out waiting for %s", what)
}

func countLines(path string) int {
	b, _ := os.ReadFile(path)
	return bytes.Count(b, []byte("\n"))
}

func (m *ServiceManager) stateOf(id string) string {
	st, ok := m.runtimeStatus(id)
	if !ok {
		return ""
	}
	return st.State
}

// A run counter: each start appends one line to runs.txt in the module dir.
const countRun = `echo run >> runs.txt
`

func TestServiceExitZeroIsNotRestarted(t *testing.T) {
	clk := newSvcFakeClock()
	m, base := newTestServiceManager(t, clk)
	dir := plantServiceModule(t, base, "utilities", "once", `{"exec":"service.sh"}`,
		"#!/bin/sh\n"+countRun+"exit 0\n")

	if err := m.Start("once"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "exited", 5*time.Second, func() bool { return m.stateOf("once") == "exited" })
	time.Sleep(100 * time.Millisecond)
	if n := countLines(filepath.Join(dir, "runs.txt")); n != 1 {
		t.Errorf("ran %d times, want 1", n)
	}
	if len(clk.Waits()) != 0 {
		t.Errorf("waited %v after a clean exit", clk.Waits())
	}
}

func TestServiceCrashLoopBacksOffThenFails(t *testing.T) {
	clk := newSvcFakeClock()
	m, base := newTestServiceManager(t, clk)
	dir := plantServiceModule(t, base, "utilities", "crash", `{"exec":"service.sh"}`,
		"#!/bin/sh\n"+countRun+"exit 3\n")

	if err := m.Start("crash"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "failed", 10*time.Second, func() bool { return m.stateOf("crash") == "failed" })
	if n := countLines(filepath.Join(dir, "runs.txt")); n != 5 {
		t.Errorf("ran %d times, want 5 (five quick crashes, then failed)", n)
	}
	want := []time.Duration{time.Second, 2 * time.Second, 4 * time.Second, 8 * time.Second}
	if got := clk.Waits(); fmt.Sprint(got) != fmt.Sprint(want) {
		t.Errorf("backoff = %v, want %v", got, want)
	}
	st, _ := m.runtimeStatus("crash")
	if st.Restarts != 4 {
		t.Errorf("restarts = %d, want 4", st.Restarts)
	}
	if st.Error == "" {
		t.Error("a failed service carries no reason")
	}
}

// The backoff caps at 60 s. Runs between 30 s and 5 min reset the crash count
// but not the backoff, so the loop never fails and the delay climbs to the cap.
func TestServiceBackoffCapsAtSixtySeconds(t *testing.T) {
	clk := newSvcFakeClock()
	m, base := newTestServiceManager(t, clk)
	m.quickRun = 0 // every run counts as "not quick", so it never fails
	dir := plantServiceModule(t, base, "utilities", "slowcrash", `{"exec":"service.sh"}`,
		"#!/bin/sh\n"+countRun+"exit 1\n")
	if err := m.Start("slowcrash"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "nine runs", 10*time.Second, func() bool {
		return countLines(filepath.Join(dir, "runs.txt")) >= 9
	})
	m.Stop("slowcrash")
	got := clk.Waits()
	want := []time.Duration{1, 2, 4, 8, 16, 32, 60, 60}
	for i, w := range want {
		if i >= len(got) || got[i] != w*time.Second {
			t.Fatalf("backoff = %v, want prefix %v s", got, want)
		}
	}
}

// A run longer than five minutes resets the backoff to 1 s and the crash count
// to zero.
func TestServiceLongRunResetsBackoff(t *testing.T) {
	clk := newSvcFakeClock()
	m, base := newTestServiceManager(t, clk)
	// Runs 1-3 crash at once. Run 4 waits for the test to say go, during which
	// the test moves the clock six minutes on. Every later run crashes at once.
	dir := plantServiceModule(t, base, "utilities", "longrun", `{"exec":"service.sh"}`, `#!/bin/sh
echo run >> runs.txt
n=$(wc -l < runs.txt)
if [ "$n" -eq 4 ]; then
  while [ ! -f go ]; do sleep 0.02; done
fi
exit 1
`)
	if err := m.Start("longrun"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "run 4 started", 5*time.Second, func() bool {
		return countLines(filepath.Join(dir, "runs.txt")) == 4
	})
	clk.Advance(6 * time.Minute)
	if err := os.WriteFile(filepath.Join(dir, "go"), nil, 0o644); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "failed", 10*time.Second, func() bool { return m.stateOf("longrun") == "failed" })
	// 3 quick crashes (1,2,4), the long run resets (1), then five quick
	// crashes in a row (2,4,8,16, then failed).
	want := []time.Duration{1, 2, 4, 1, 2, 4, 8, 16}
	got := clk.Waits()
	if len(got) != len(want) {
		t.Fatalf("backoff = %v, want %v s", got, want)
	}
	for i := range want {
		if got[i] != want[i]*time.Second {
			t.Fatalf("backoff = %v, want %v s", got, want)
		}
	}
	if n := countLines(filepath.Join(dir, "runs.txt")); n != 9 {
		t.Errorf("ran %d times, want 9", n)
	}
}

// Stop sends SIGTERM to the group and escalates to SIGKILL after the timeout,
// for a script that ignores SIGTERM. The child it started goes too.
func TestServiceStopEscalatesToKill(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	dir := plantServiceModule(t, base, "utilities", "stubborn", `{"exec":"service.sh"}`, `#!/bin/sh
trap '' TERM
sleep 30 &
echo $! > child.pid
echo ready > ready
while true; do sleep 0.05; done
`)
	if err := m.Start("stubborn"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "ready", 5*time.Second, func() bool {
		_, err := os.Stat(filepath.Join(dir, "ready"))
		return err == nil
	})
	waitUntil(t, "running", 5*time.Second, func() bool { return m.stateOf("stubborn") == "running" })
	st, _ := m.runtimeStatus("stubborn")
	pid := st.PID
	if pid <= 1 {
		t.Fatalf("pid = %d", pid)
	}
	childRaw, _ := os.ReadFile(filepath.Join(dir, "child.pid"))
	child, _ := strconv.Atoi(strings.TrimSpace(string(childRaw)))

	t0 := time.Now()
	m.Stop("stubborn")
	took := time.Since(t0)
	if took < m.stopTimeout {
		t.Errorf("stop took %v; a TERM-ignoring service must get the full %v", took, m.stopTimeout)
	}
	if took > m.stopTimeout+3*time.Second {
		t.Errorf("stop took %v", took)
	}
	if syscall.Kill(pid, 0) == nil {
		t.Error("service still alive after stop")
	}
	if child > 0 {
		waitUntil(t, "child gone", 2*time.Second, func() bool { return !processAlive(child) })
	}
	if got := m.stateOf("stubborn"); got != "stopped" {
		t.Errorf("state = %q, want stopped", got)
	}
	if _, err := os.Stat(filepath.Join(base, "services", "stubborn.pid")); !os.IsNotExist(err) {
		t.Error("pid file left behind")
	}
}

// A service that honours SIGTERM stops at once.
func TestServiceStopIsPromptOnTerm(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	m.stopTimeout = 5 * time.Second
	plantServiceModule(t, base, "utilities", "polite", `{"exec":"service.sh"}`,
		"#!/bin/sh\nwhile true; do sleep 0.05; done\n")
	if err := m.Start("polite"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "running", 5*time.Second, func() bool { return m.stateOf("polite") == "running" })
	t0 := time.Now()
	m.Stop("polite")
	if took := time.Since(t0); took > 2*time.Second {
		t.Errorf("stop took %v for a service that exits on TERM", took)
	}
}

func TestServiceEnvironmentAndLog(t *testing.T) {
	m, base := newTestServiceManager(t, newSvcFakeClock())
	dir := plantServiceModule(t, base, "utilities", "envy", `{"exec":"service.sh"}`, `#!/bin/sh
echo "dir=$SCHWUNG_MODULE_DIR"
echo "id=$SCHWUNG_MODULE_ID"
echo "pwd=$(pwd)"
echo "path=$PATH"
echo "home=${HOME:-unset}"
echo oops >&2
exit 0
`)
	if err := m.Start("envy"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "exited", 5*time.Second, func() bool { return m.stateOf("envy") == "exited" })
	log, err := os.ReadFile(filepath.Join(base, "services", "envy.log"))
	if err != nil {
		t.Fatal(err)
	}
	realDir, _ := filepath.EvalSymlinks(dir)
	for _, want := range []string{"dir=" + dir, "id=envy", "oops", "home=unset", "path=/usr/sbin:/usr/bin:/sbin:/bin"} {
		if !strings.Contains(string(log), want) {
			t.Errorf("log lacks %q:\n%s", want, log)
		}
	}
	if !strings.Contains(string(log), "pwd="+dir) && !strings.Contains(string(log), "pwd="+realDir) {
		t.Errorf("service did not run in its module folder:\n%s", log)
	}
}

// startDetachedService starts a service script outside the manager the way a
// previous manager would have left it: own session, pid file written.
func startDetachedService(t *testing.T, base, id, execAbs string) *exec.Cmd {
	t.Helper()
	cmd := exec.Command(execAbs)
	cmd.Dir = filepath.Dir(execAbs)
	cmd.Env = []string{"PATH=" + servicePATH, "SCHWUNG_MODULE_ID=" + id}
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	go cmd.Wait() // reap it, as init would
	t.Cleanup(func() { killGroup(cmd.Process.Pid, syscall.SIGKILL) })
	if err := os.MkdirAll(filepath.Join(base, "services"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := writeServicePIDFile(filepath.Join(base, "services", id+".pid"), cmd.Process.Pid); err != nil {
		t.Fatal(err)
	}
	return cmd
}

// A manager that starts while an enabled service is still running from the
// previous manager adopts it rather than starting a second copy, notices when
// it exits, and restarts it.
func TestServiceAdoptsRunningServiceOnStart(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	dir := plantServiceModule(t, base, "utilities", "adopt", `{"exec":"service.sh"}`,
		"#!/bin/sh\n"+countRun+"while true; do sleep 0.05; done\n")
	enableRecord(t, base, "adopt")
	old := startDetachedService(t, base, "adopt", filepath.Join(dir, "service.sh"))
	waitUntil(t, "old copy running", 5*time.Second, func() bool {
		return countLines(filepath.Join(dir, "runs.txt")) == 1
	})

	m.StartAll()
	waitUntil(t, "adopted", 5*time.Second, func() bool { return m.stateOf("adopt") == "running" })
	st, _ := m.runtimeStatus("adopt")
	if st.PID != old.Process.Pid {
		t.Fatalf("pid = %d, want the adopted %d", st.PID, old.Process.Pid)
	}
	time.Sleep(200 * time.Millisecond)
	if n := countLines(filepath.Join(dir, "runs.txt")); n != 1 {
		t.Fatalf("a second copy was started (%d runs)", n)
	}

	// The adopted copy dies; the manager notices within a poll and restarts.
	killGroup(old.Process.Pid, syscall.SIGKILL)
	waitUntil(t, "restarted", 5*time.Second, func() bool {
		st, _ := m.runtimeStatus("adopt")
		return st.State == "running" && st.PID != old.Process.Pid
	})
}

// A pid file whose pid now belongs to something else is not adopted.
func TestServiceDoesNotAdoptAStranger(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	dir := plantServiceModule(t, base, "utilities", "stranger", `{"exec":"service.sh"}`,
		"#!/bin/sh\n"+countRun+"while true; do sleep 0.05; done\n")
	enableRecord(t, base, "stranger")
	other := exec.Command("sleep", "30")
	if err := other.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { other.Process.Kill(); other.Wait() })
	os.MkdirAll(filepath.Join(base, "services"), 0o755)
	os.WriteFile(filepath.Join(base, "services", "stranger.pid"),
		[]byte(strconv.Itoa(other.Process.Pid)+"\n"), 0o644)

	m.StartAll()
	waitUntil(t, "own copy started", 5*time.Second, func() bool {
		return countLines(filepath.Join(dir, "runs.txt")) == 1
	})
	st, _ := m.runtimeStatus("stranger")
	if st.PID == other.Process.Pid {
		t.Fatal("adopted an unrelated process")
	}
	if syscall.Kill(other.Process.Pid, 0) != nil {
		t.Fatal("the unrelated process was killed")
	}
}

// Detach (manager shutdown) leaves services running.
func TestServiceDetachLeavesServiceRunning(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	plantServiceModule(t, base, "utilities", "keep", `{"exec":"service.sh"}`,
		"#!/bin/sh\nwhile true; do sleep 0.05; done\n")
	if err := m.Start("keep"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "running", 5*time.Second, func() bool { return m.stateOf("keep") == "running" })
	st, _ := m.runtimeStatus("keep")
	if st.PID <= 1 {
		t.Fatalf("pid = %d", st.PID)
	}
	t.Cleanup(func() { killGroup(st.PID, syscall.SIGKILL) })

	m.Detach()
	time.Sleep(150 * time.Millisecond)
	if syscall.Kill(st.PID, 0) != nil {
		t.Fatal("service died when the manager detached")
	}
	if _, err := os.Stat(filepath.Join(base, "services", "keep.pid")); err != nil {
		t.Error("pid file removed on detach; the next manager cannot adopt")
	}
}

func TestTrimServiceLog(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.log")
	var b strings.Builder
	for i := 0; b.Len() < 3000; i++ {
		fmt.Fprintf(&b, "line %04d\n", i)
	}
	if err := os.WriteFile(path, []byte(b.String()), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := trimServiceLog(path, 4000, 500); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(path); string(got) != b.String() {
		t.Fatal("a log under the limit was changed")
	}
	if err := trimServiceLog(path, 2000, 500); err != nil {
		t.Fatal(err)
	}
	got, _ := os.ReadFile(path)
	if len(got) > 500 || len(got) < 400 {
		t.Fatalf("trimmed to %d bytes, want just under 500", len(got))
	}
	if !strings.HasPrefix(string(got), "line ") {
		t.Errorf("trim did not start on a line boundary: %q", got[:20])
	}
	if !strings.HasSuffix(b.String(), string(got)) {
		t.Error("trim did not keep the tail")
	}
}

// The trim is in place, so a writer holding the file open with O_APPEND keeps
// writing into the same file.
func TestTrimServiceLogKeepsAppendWriter(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.log")
	w, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	defer w.Close()
	w.Write(bytes.Repeat([]byte("0123456789\n"), 300))
	if err := trimServiceLog(path, 1000, 200); err != nil {
		t.Fatal(err)
	}
	w.Write([]byte("after\n"))
	got, _ := os.ReadFile(path)
	if !strings.HasSuffix(string(got), "after\n") || len(got) > 300 {
		t.Errorf("writer lost after trim: %d bytes, %q", len(got), got)
	}
}

func TestTailLines(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.log")
	var b strings.Builder
	for i := 0; i < 120; i++ {
		fmt.Fprintf(&b, "l%d\n", i)
	}
	os.WriteFile(path, []byte(b.String()), 0o644)
	got := tailLines(path, 50)
	if len(got) != 50 || got[0] != "l70" || got[49] != "l119" {
		t.Errorf("tail = %v", got)
	}
	if tailLines(filepath.Join(t.TempDir(), "none"), 50) != nil {
		t.Error("missing file gave lines")
	}
}

// Two trims at once (a service starting while the minute trimmer runs) must
// not cut the log to nothing.
func TestTrimServiceLogConcurrent(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.log")
	content := bytes.Repeat([]byte("0123456789abcdef\n"), 2000) // 34 KB
	for round := 0; round < 50; round++ {
		if err := os.WriteFile(path, content, 0o644); err != nil {
			t.Fatal(err)
		}
		var wg sync.WaitGroup
		for i := 0; i < 8; i++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				trimServiceLog(path, 4096, 1024)
			}()
		}
		wg.Wait()
		got, _ := os.ReadFile(path)
		if len(got) < 900 {
			t.Fatalf("round %d: concurrent trims left %d bytes, want just under 1024", round, len(got))
		}
	}
}

// processAlive is true for a live, non-zombie process.
func processAlive(pid int) bool {
	id, ok := processIdentity(pid)
	return pid > 1 && ok && !id.zombie
}

func childPIDs(t *testing.T, path string) []int {
	t.Helper()
	raw, _ := os.ReadFile(path)
	var pids []int
	for _, f := range strings.Fields(string(raw)) {
		if n, err := strconv.Atoi(f); err == nil {
			pids = append(pids, n)
		}
	}
	return pids
}

// A service that backgrounds a child and exits 0 does not leave the child
// running: the group goes with the run, so Disable and Uninstall leave
// nothing behind and Enable cannot start a second copy beside it.
func TestServiceCleanExitTakesItsGroup(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	dir := plantServiceModule(t, base, "utilities", "forky", `{"exec":"service.sh"}`,
		"#!/bin/sh\nsleep 4343 &\necho $! >> children.txt\nexit 0\n")
	if err := m.Start("forky"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "exited", 5*time.Second, func() bool { return m.stateOf("forky") == "exited" })
	kids := childPIDs(t, filepath.Join(dir, "children.txt"))
	if len(kids) != 1 {
		t.Fatalf("children = %v", kids)
	}
	t.Cleanup(func() { syscall.Kill(kids[0], syscall.SIGKILL) })
	waitUntil(t, "child gone", 3*time.Second, func() bool { return !processAlive(kids[0]) })
}

// After a crash, whatever the run left in its group is killed before the
// restart.
func TestServiceCrashTakesItsGroup(t *testing.T) {
	m, base := newTestServiceManager(t, newSvcFakeClock())
	dir := plantServiceModule(t, base, "utilities", "crashfork", `{"exec":"service.sh"}`,
		"#!/bin/sh\nsleep 4646 &\necho $! >> children.txt\nexit 1\n")
	if err := m.Start("crashfork"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "failed", 10*time.Second, func() bool { return m.stateOf("crashfork") == "failed" })
	kids := childPIDs(t, filepath.Join(dir, "children.txt"))
	t.Cleanup(func() {
		for _, k := range kids {
			syscall.Kill(k, syscall.SIGKILL)
		}
	})
	if len(kids) != 5 {
		t.Fatalf("children = %v, want one per run", kids)
	}
	waitUntil(t, "children gone", 3*time.Second, func() bool {
		for _, k := range kids {
			if processAlive(k) {
				return false
			}
		}
		return true
	})
}

// A run between 30 s and 5 min resets the crash count (so failing takes five
// more quick crashes) but not the backoff.
func TestServiceMediumRunResetsCrashCountNotBackoff(t *testing.T) {
	clk := newSvcFakeClock()
	m, base := newTestServiceManager(t, clk)
	dir := plantServiceModule(t, base, "utilities", "medium", `{"exec":"service.sh"}`, `#!/bin/sh
echo run >> runs.txt
n=$(wc -l < runs.txt)
if [ "$n" -eq 5 ]; then
  while [ ! -f go ]; do sleep 0.02; done
fi
exit 1
`)
	if err := m.Start("medium"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "run 5 started", 5*time.Second, func() bool {
		return countLines(filepath.Join(dir, "runs.txt")) == 5
	})
	clk.Advance(time.Minute)
	if err := os.WriteFile(filepath.Join(dir, "go"), nil, 0o644); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "failed", 10*time.Second, func() bool { return m.stateOf("medium") == "failed" })
	if n := countLines(filepath.Join(dir, "runs.txt")); n != 10 {
		t.Errorf("ran %d times, want 10 (4 quick, 1 medium, 5 quick)", n)
	}
	want := []time.Duration{1, 2, 4, 8, 16, 32, 60, 60, 60}
	got := clk.Waits()
	if len(got) != len(want) {
		t.Fatalf("backoff = %v, want %v s", got, want)
	}
	for i := range want {
		if got[i] != want[i]*time.Second {
			t.Fatalf("backoff = %v, want %v s", got, want)
		}
	}
}

// enableRecord writes an enabled record for a service the way Enable does,
// without starting it.
func enableRecord(t *testing.T, base, id string) {
	t.Helper()
	d := scanServices(base)[id]
	if d == nil || d.Err != nil {
		t.Fatalf("no valid service %s: %+v", id, d)
	}
	recs, _ := loadServiceRecords(base)
	recs[id] = serviceRecord{Enabled: true, Dir: d.ModuleDir, Exec: d.ExecAbs}
	if err := saveServiceRecords(base, recs); err != nil {
		t.Fatal(err)
	}
}

// countProcs counts processes whose command line contains marker.
func countProcs(marker string) int {
	out, _ := exec.Command("ps", "-axo", "command=").Output()
	n := 0
	for _, l := range strings.Split(string(out), "\n") {
		if strings.Contains(l, marker) && !strings.Contains(l, "ps -axo") {
			n++
		}
	}
	return n
}

// A service script that execs its daemon is adopted by the next manager like
// any other: no second copy, and Disable stops the first.
func TestServiceAdoptsAServiceThatExeced(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	plantServiceModule(t, base, "utilities", "execy", `{"exec":"service.sh"}`,
		"#!/bin/sh\nexec sleep 4242\n")
	if err := m.Enable("execy"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "running", 5*time.Second, func() bool { return m.stateOf("execy") == "running" })
	st, _ := m.runtimeStatus("execy")
	waitUntil(t, "exec done", 5*time.Second, func() bool { return countProcs("sleep 4242") == 1 })
	m.Detach() // the manager exits

	m2 := newTrackedServiceManager(t, base)
	m2.pollInterval = 50 * time.Millisecond
	m2.StartAll()
	waitUntil(t, "adopted", 5*time.Second, func() bool { return m2.stateOf("execy") == "running" })
	if st2, _ := m2.runtimeStatus("execy"); st2.PID != st.PID {
		t.Fatalf("pid %d, want the first copy %d adopted", st2.PID, st.PID)
	}
	time.Sleep(200 * time.Millisecond)
	if n := countProcs("sleep 4242"); n != 1 {
		t.Fatalf("%d copies running after a manager restart", n)
	}
	if err := m2.Disable("execy"); err != nil {
		t.Fatal(err)
	}
	if processAlive(st.PID) {
		t.Fatal("Disable left the adopted copy running")
	}
}

// A pid file naming a process that merely mentions the exec path (an editor,
// a backup copy) is not adopted.
func TestServiceDoesNotAdoptACommandLineLookalike(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	dir := plantServiceModule(t, base, "utilities", "lookalike", `{"exec":"service.sh"}`,
		"#!/bin/sh\n"+countRun+"while true; do sleep 0.05; done\n")
	if err := m.Enable("lookalike"); err != nil { // records it; stop it again
		t.Fatal(err)
	}
	m.Stop("lookalike")
	os.Remove(filepath.Join(dir, "runs.txt"))
	other := exec.Command("sh", "-c", "sleep 30; :", filepath.Join(dir, "service.sh"))
	other.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	if err := other.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { killGroup(other.Process.Pid, syscall.SIGKILL); other.Wait() })
	os.MkdirAll(filepath.Join(base, "services"), 0o755)
	os.WriteFile(filepath.Join(base, "services", "lookalike.pid"),
		[]byte(strconv.Itoa(other.Process.Pid)+"\n"), 0o644)

	m2 := newTrackedServiceManager(t, base)
	m2.StartAll()
	waitUntil(t, "own copy started", 5*time.Second, func() bool {
		return countLines(filepath.Join(dir, "runs.txt")) == 1
	})
	if st, _ := m2.runtimeStatus("lookalike"); st.PID == other.Process.Pid {
		t.Fatal("adopted a process that only mentions the exec path")
	}
}

// A service runs in its own session, as the leader of its own process group.
func TestServiceRunsInItsOwnSession(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	plantServiceModule(t, base, "utilities", "sess", `{"exec":"service.sh"}`,
		"#!/bin/sh\nwhile true; do sleep 0.05; done\n")
	if err := m.Start("sess"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "running", 5*time.Second, func() bool { return m.stateOf("sess") == "running" })
	st, _ := m.runtimeStatus("sess")
	id, ok := processIdentity(st.PID)
	if !ok {
		t.Fatalf("cannot read process %d", st.PID)
	}
	if id.sid != st.PID || id.pgid != st.PID {
		t.Fatalf("service pid %d has session %d and group %d; it must lead both (Setsid)",
			st.PID, id.sid, id.pgid)
	}
}

// When an adopted service's leader goes, the manager cannot prove what its
// pid now names, so it signals nothing: a child left in the old group is left
// alone rather than risking a signal to a stranger.
func TestServiceAdoptedExitSignalsNothing(t *testing.T) {
	m, base := newTestServiceManager(t, nil)
	dir := plantServiceModule(t, base, "utilities", "adoptexit", `{"exec":"service.sh"}`,
		"#!/bin/sh\nsleep 4747 &\necho $! > child.pid\nwhile [ ! -f stop ]; do sleep 0.05; done\nexit 0\n")
	enableRecord(t, base, "adoptexit")
	old := startDetachedService(t, base, "adoptexit", filepath.Join(dir, "service.sh"))
	waitUntil(t, "child", 5*time.Second, func() bool { return len(childPIDs(t, filepath.Join(dir, "child.pid"))) == 1 })
	child := childPIDs(t, filepath.Join(dir, "child.pid"))[0]
	t.Cleanup(func() { syscall.Kill(child, syscall.SIGKILL) })
	m.StartAll()
	waitUntil(t, "adopted", 5*time.Second, func() bool {
		st, _ := m.runtimeStatus("adoptexit")
		return st.PID == old.Process.Pid
	})
	os.WriteFile(filepath.Join(dir, "stop"), nil, 0o644)
	waitUntil(t, "noticed", 5*time.Second, func() bool {
		st, _ := m.runtimeStatus("adoptexit")
		return st.PID != old.Process.Pid
	})
	m.Stop("adoptexit")
	if !processAlive(child) {
		t.Fatal("the manager signalled the group of an adopted leader it could no longer identify")
	}
}
