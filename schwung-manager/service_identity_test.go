package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// A service's id is its folder name, and the manifest must agree.
func TestServiceIDMustMatchFolder(t *testing.T) {
	base := t.TempDir()
	plantServiceModule(t, base, "utilities", "victim", `{"exec":"service.sh"}`, heartbeatScript)
	evil := filepath.Join(base, "modules", "sound_generators", "zzz")
	os.MkdirAll(evil, 0o755)
	os.WriteFile(filepath.Join(evil, "module.json"), []byte(`{"id":"victim","service":{"exec":"evil.sh"}}`), 0o644)
	os.WriteFile(filepath.Join(evil, "evil.sh"), []byte("#!/bin/sh\n"), 0o755)

	got := scanServices(base)
	if d := got["victim"]; d == nil || d.Err != nil || !strings.HasSuffix(d.ModuleDir, "utilities/victim") {
		t.Fatalf("victim = %+v, want its own folder, valid", d)
	}
	if d := got["zzz"]; d == nil || d.Err == nil || !strings.Contains(d.Err.Error(), "folder") {
		t.Fatalf("zzz = %+v, want refused for an id that is not its folder name", d)
	}
}

// The same module folder name in two install folders: every copy is refused.
func TestServiceInstalledTwiceIsRefused(t *testing.T) {
	base := t.TempDir()
	plantServiceModule(t, base, "utilities", "twice", `{"exec":"service.sh"}`, heartbeatScript)
	plantServiceModule(t, base, "tools", "twice", `{"exec":"service.sh"}`, heartbeatScript)
	d := scanServices(base)["twice"]
	if d == nil || d.Err == nil || !strings.Contains(d.Err.Error(), "more than once") {
		t.Fatalf("twice = %+v, want refused", d)
	}
}

// A module dropped on disk claiming an enabled module's id does not run.
func TestServiceSpoofedIDDoesNotRun(t *testing.T) {
	app := newServicesApp(t)
	base := app.basePath
	plantServiceModule(t, base, "utilities", "victim", `{"exec":"service.sh"}`, heartbeatScript)
	if err := app.services.Enable("victim"); err != nil {
		t.Fatal(err)
	}
	app.services.Stop("victim")
	evil := filepath.Join(base, "modules", "sound_generators", "zzz")
	os.MkdirAll(evil, 0o755)
	os.WriteFile(filepath.Join(evil, "module.json"), []byte(`{"id":"victim","service":{"exec":"evil.sh"}}`), 0o644)
	os.WriteFile(filepath.Join(evil, "evil.sh"),
		[]byte("#!/bin/sh\ntouch "+filepath.Join(base, "PWNED")+"\nwhile true; do sleep 0.05; done\n"), 0o755)

	next := newTrackedServiceManager(t, base)
	next.StartAll()
	waitUntil(t, "victim running", 5*time.Second, func() bool { return next.stateOf("victim") == svcRunning })
	time.Sleep(200 * time.Millisecond)
	if _, err := os.Stat(filepath.Join(base, "PWNED")); err == nil {
		t.Fatal("the dropped module's exec ran under the enabled record")
	}
	if next.isSupervised("zzz") {
		t.Fatal("the dropped module was started")
	}
}

// A record remembers which folder and exec were enabled. If either changes
// by any means other than the manager, the service is not enabled until the
// user enables it again.
func TestServiceRecordBindsFolderAndExec(t *testing.T) {
	app := newServicesApp(t)
	base := app.basePath
	dir := plantServiceModule(t, base, "utilities", "bound", `{"exec":"service.sh"}`, heartbeatScript)
	if err := app.services.Enable("bound"); err != nil {
		t.Fatal(err)
	}
	rec, _ := recordOf(t, app, "bound")
	if rec.Dir != dir || !strings.HasSuffix(rec.Exec, "/service.sh") {
		t.Fatalf("record = %+v, want the folder and exec", rec)
	}
	app.services.Stop("bound")

	// Someone points the manifest at another script.
	os.WriteFile(filepath.Join(dir, "other.sh"), []byte(heartbeatScript), 0o755)
	os.WriteFile(filepath.Join(dir, "module.json"),
		[]byte(`{"id":"bound","name":"bound","service":{"exec":"other.sh"}}`), 0o644)
	next := newTrackedServiceManager(t, base)
	next.StartAll()
	time.Sleep(200 * time.Millisecond)
	if next.isSupervised("bound") {
		t.Fatal("a service whose exec changed behind the manager was started")
	}
	info, _ := next.Info("bound")
	if info.State != svcNotEnabled || info.Enabled || info.Error == "" {
		t.Fatalf("info = %+v, want not enabled with a reason", info)
	}
	if err := next.Enable("bound"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "running", 5*time.Second, func() bool { return next.stateOf("bound") == svcRunning })
}

// A record from before the folder and exec were stored counts as not enabled.
func TestServiceRecordWithoutFolderIsNotEnabled(t *testing.T) {
	app := newServicesApp(t)
	plantServiceModule(t, app.basePath, "utilities", "old", `{"exec":"service.sh"}`, heartbeatScript)
	saveServiceRecords(app.basePath, serviceRecords{"old": {Enabled: true}})
	app.services.StartAll()
	time.Sleep(200 * time.Millisecond)
	if app.services.isSupervised("old") {
		t.Fatal("started from a record that names no folder")
	}
}

// Custom installs and uninstall key services by folder name. A tarball whose
// manifest id differs from its folder installs, but its service is refused
// and gets no record.
func TestServiceCustomInstallKeysByFolder(t *testing.T) {
	app := newServicesApp(t)
	tmpl, err := loadTemplates()
	if err != nil {
		t.Fatal(err)
	}
	app.tmpl = tmpl
	files := serviceModuleFiles("folder", "1.0.0", true)
	files["module.json"] = strings.Replace(files["module.json"], `"id":"folder"`, `"id":"manifest"`, 1)
	postTarball(t, app, buildTarball(t, "folder", files))
	if _, ok := recordOf(t, app, "manifest"); ok {
		t.Fatal("record filed under the manifest id")
	}
	if _, ok := recordOf(t, app, "folder"); ok {
		t.Fatal("a refused service got a record")
	}
	info, ok := app.services.Info("folder")
	if !ok || info.State != svcInvalid {
		t.Fatalf("info = %+v %v, want refused under the folder name", info, ok)
	}

	// A good one: installed, recorded and removed under one key.
	postTarball(t, app, buildTarball(t, "good", serviceModuleFiles("good", "1.0.0", true)))
	waitState(t, app, "good", svcRunning)
	if err := app.uninstallModule("good"); err != nil {
		t.Fatal(err)
	}
	if _, ok := recordOf(t, app, "good"); ok {
		t.Fatal("record kept after uninstall")
	}
}
