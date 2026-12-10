package main

import (
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

// A service's log or pid file that is a symlink is never followed: the
// target is left exactly as it was, and the service does not start.
func TestServiceFilesDoNotFollowSymlinks(t *testing.T) {
	m, base := newTestServiceManager(t, newSvcFakeClock())
	plantServiceModule(t, base, "utilities", "linky", `{"exec":"service.sh"}`, "#!/bin/sh\necho hi\nexit 0\n")
	sentinel := filepath.Join(base, "features.json")
	content := strings.Repeat("A", 2<<20) + "\nTAIL\n"
	if err := os.WriteFile(sentinel, []byte(content), 0o644); err != nil {
		t.Fatal(err)
	}
	os.MkdirAll(filepath.Join(base, "services"), 0o755)
	logPath := filepath.Join(base, "services", "linky.log")
	if err := os.Symlink(sentinel, logPath); err != nil {
		t.Fatal(err)
	}

	if err := trimServiceLog(logPath, 1<<20, 1024); err == nil {
		t.Error("trim followed a symlink without complaint")
	}
	if got := tailLines(logPath, 50); got != nil {
		t.Errorf("tail read through a symlink: %d lines", len(got))
	}
	if err := m.Start("linky"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "settled", 5*time.Second, func() bool {
		s := m.stateOf("linky")
		return s == svcFailed || s == svcExited
	})
	if got := m.stateOf("linky"); got != svcFailed {
		t.Errorf("state = %q, want failed (log is a symlink)", got)
	}
	if st, _ := m.runtimeStatus("linky"); !strings.Contains(st.Error, "log") {
		t.Errorf("error %q does not name the log", st.Error)
	}
	if b, _ := os.ReadFile(sentinel); string(b) != content {
		t.Fatalf("the symlink's target changed (%d bytes, was %d)", len(b), len(content))
	}

	// The pid file: written by replacing the link, never through it.
	os.Remove(logPath)
	pidPath := filepath.Join(base, "services", "linky.pid")
	if err := os.Symlink(sentinel, pidPath); err != nil {
		t.Fatal(err)
	}
	if _, _, ok := readServicePIDFile(pidPath); ok {
		t.Error("read a pid file through a symlink")
	}
	if err := writeServicePIDFile(pidPath, os.Getpid()); err != nil {
		t.Fatal(err)
	}
	if b, _ := os.ReadFile(sentinel); string(b) != content {
		t.Fatal("writing the pid file changed the symlink's target")
	}
	if info, _ := os.Lstat(pidPath); info == nil || !info.Mode().IsRegular() {
		t.Error("the pid file is not a regular file after writing")
	}
	if pid, _, ok := readServicePIDFile(pidPath); !ok || pid != os.Getpid() {
		t.Errorf("pid file read back %d %v, want %s", pid, ok, strconv.Itoa(os.Getpid()))
	}
}
