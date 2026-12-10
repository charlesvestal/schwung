package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// The device-check fixture (tests/fixtures/service-module) is a valid service
// and writes heartbeats.
func TestServiceFixtureModuleRuns(t *testing.T) {
	src := filepath.Join("..", "tests", "fixtures", "service-module")
	m, base := newTestServiceManager(t, nil)
	dir := filepath.Join(base, "modules", "utilities", "service-test")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	for _, f := range []string{"module.json", "service.sh"} {
		b, err := os.ReadFile(filepath.Join(src, f))
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, f), b, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	if err := m.Start("service-test"); err != nil {
		t.Fatal(err)
	}
	log := filepath.Join(base, "services", "service-test.log")
	waitUntil(t, "heartbeat", 5*time.Second, func() bool {
		b, _ := os.ReadFile(log)
		return strings.Contains(string(b), "heartbeat 1") && strings.Contains(string(b), "id=service-test")
	})
}
