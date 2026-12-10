// The services.json rules (design table, docs/plans/2026-12-10-module-services-
// design.md), driven through the real install, update and uninstall paths.
package main

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"io"
	"mime/multipart"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

// buildTarball makes a release tarball <id>/<name> for each file. A name
// ending in .sh is executable.
func buildTarball(t *testing.T, id string, files map[string]string) []byte {
	t.Helper()
	var buf bytes.Buffer
	gz := gzip.NewWriter(&buf)
	tw := tar.NewWriter(gz)
	if err := tw.WriteHeader(&tar.Header{Name: id + "/", Typeflag: tar.TypeDir, Mode: 0o755}); err != nil {
		t.Fatal(err)
	}
	for name, body := range files {
		mode := int64(0o644)
		if strings.HasSuffix(name, ".sh") {
			mode = 0o755
		}
		if err := tw.WriteHeader(&tar.Header{Name: id + "/" + name, Typeflag: tar.TypeReg,
			Mode: mode, Size: int64(len(body))}); err != nil {
			t.Fatal(err)
		}
		tw.Write([]byte(body))
	}
	tw.Close()
	gz.Close()
	return buf.Bytes()
}

const heartbeatScript = "#!/bin/sh\necho run >> runs.txt\nwhile true; do sleep 0.05; done\n"

func serviceModuleFiles(id, version string, withService bool) map[string]string {
	block := ""
	if withService {
		block = `,"service":{"exec":"service.sh"}`
	}
	files := map[string]string{
		"module.json": `{"id":"` + id + `","name":"` + id + `","version":"` + version +
			`","component_type":"utility"` + block + `}`,
	}
	if withService {
		files["service.sh"] = heartbeatScript
	}
	return files
}

// releaseServer serves user/repo's release.json and one tarball, which a test
// swaps to publish a new version.
type releaseServer struct {
	srv     *httptest.Server
	mu      sync.Mutex
	tarball []byte
	version string
}

func newReleaseServer(t *testing.T, id string) *releaseServer {
	t.Helper()
	rs := &releaseServer{}
	rs.srv = httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		rs.mu.Lock()
		defer rs.mu.Unlock()
		switch r.URL.Path {
		case "/user/repo/main/release.json":
			io.WriteString(w, `{"version":"`+rs.version+`","download_url":"`+rs.srv.URL+`/dl/`+id+`.tar.gz"}`)
		case "/dl/" + id + ".tar.gz":
			w.Write(rs.tarball)
		default:
			http.NotFound(w, r)
		}
	}))
	t.Cleanup(rs.srv.Close)
	old := rawGitHubBase
	rawGitHubBase = rs.srv.URL
	t.Cleanup(func() { rawGitHubBase = old })
	return rs
}

func (rs *releaseServer) publish(t *testing.T, id, version string, withService bool) {
	rs.mu.Lock()
	defer rs.mu.Unlock()
	rs.version = version
	rs.tarball = buildTarball(t, id, serviceModuleFiles(id, version, withService))
}

// postTarball installs a tarball through the custom-install upload form.
func postTarball(t *testing.T, app *App, tarball []byte) *httptest.ResponseRecorder {
	t.Helper()
	var body bytes.Buffer
	mw := multipart.NewWriter(&body)
	mw.WriteField("source", "tarball")
	fw, _ := mw.CreateFormFile("file", "custom.tar.gz")
	fw.Write(tarball)
	mw.Close()
	r := httptest.NewRequest(http.MethodPost, "/modules/install-custom", &body)
	r.Header.Set("Content-Type", mw.FormDataContentType())
	w := httptest.NewRecorder()
	app.handleCustomInstall(w, r)
	return w
}

func newServicesApp(t *testing.T, catalog ...CatalogModule) *App {
	t.Helper()
	app := depsApp(t, catalog)
	app.services = newTrackedServiceManager(t, app.basePath)
	app.services.stopTimeout = 500 * time.Millisecond
	return app
}

func catalogEntry(id string) CatalogModule {
	return CatalogModule{ID: id, Name: id, ComponentType: "utility",
		GithubRepo: "user/repo", DefaultBranch: "main", AssetName: id + "-module.tar.gz"}
}

func recordOf(t *testing.T, app *App, id string) (serviceRecord, bool) {
	t.Helper()
	recs, err := loadServiceRecords(app.basePath)
	if err != nil {
		t.Fatal(err)
	}
	r, ok := recs[id]
	return r, ok
}

func serviceState(app *App, id string) string {
	info, _ := app.services.Info(id)
	return info.State
}

func waitState(t *testing.T, app *App, id, want string) {
	t.Helper()
	waitUntil(t, id+" "+want, 5*time.Second, func() bool { return serviceState(app, id) == want })
}

// Row 1: first install through the manager -> recorded on, started.
func TestServiceFirstInstallRecordsOnAndStarts(t *testing.T) {
	rs := newReleaseServer(t, "svc")
	rs.publish(t, "svc", "1.0.0", true)
	app := newServicesApp(t, catalogEntry("svc"))

	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	if rec, ok := recordOf(t, app, "svc"); !ok || !rec.Enabled || rec.UpdateAdded {
		t.Fatalf("record = %+v (present %v), want enabled", rec, ok)
	}
	waitState(t, app, "svc", svcRunning)
	if s := app.serviceFlashSuffix("svc"); !strings.Contains(s, "background+service") {
		t.Errorf("install message suffix %q does not mention the service", s)
	}
}

// Row 2: an update that newly adds a service -> recorded off, flagged, not
// started.
func TestServiceUpdateThatAddsServiceIsOff(t *testing.T) {
	rs := newReleaseServer(t, "svc")
	rs.publish(t, "svc", "1.0.0", false)
	app := newServicesApp(t, catalogEntry("svc"))
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	if _, ok := recordOf(t, app, "svc"); ok {
		t.Fatal("a module without a service got a record")
	}

	rs.publish(t, "svc", "1.1.0", true)
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	rec, ok := recordOf(t, app, "svc")
	if !ok || rec.Enabled || !rec.UpdateAdded {
		t.Fatalf("record = %+v (present %v), want off and update_added", rec, ok)
	}
	time.Sleep(150 * time.Millisecond)
	if got := serviceState(app, "svc"); got != svcUpdateAdd {
		t.Fatalf("state = %q, want %q", got, svcUpdateAdd)
	}
	if _, err := os.Stat(filepath.Join(app.findModuleDir("svc"), "runs.txt")); err == nil {
		t.Fatal("the service ran")
	}
	if s := app.serviceFlashSuffix("svc"); !strings.Contains(s, "update+adds") {
		t.Errorf("update message suffix %q does not say the update adds a service", s)
	}

	// Enable clears the flag and starts it.
	if err := app.services.Enable("svc"); err != nil {
		t.Fatal(err)
	}
	if rec, _ := recordOf(t, app, "svc"); !rec.Enabled || rec.UpdateAdded {
		t.Fatalf("after enable: %+v", rec)
	}
	waitState(t, app, "svc", svcRunning)
}

// Row 3: an update with the service recorded keeps its setting; a running one
// is stopped before the files change and started again after.
func TestServiceUpdateKeepsSetting(t *testing.T) {
	rs := newReleaseServer(t, "svc")
	rs.publish(t, "svc", "1.0.0", true)
	app := newServicesApp(t, catalogEntry("svc"))
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "svc", svcRunning)
	before, _ := app.services.Info("svc")

	rs.publish(t, "svc", "1.1.0", true)
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "restarted", 5*time.Second, func() bool {
		info, _ := app.services.Info("svc")
		return info.State == svcRunning && info.PID != before.PID
	})
	if rec, _ := recordOf(t, app, "svc"); !rec.Enabled {
		t.Fatalf("update lost the on setting: %+v", rec)
	}

	// Off stays off across an update.
	if err := app.services.Disable("svc"); err != nil {
		t.Fatal(err)
	}
	rs.publish(t, "svc", "1.2.0", true)
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	if rec, _ := recordOf(t, app, "svc"); rec.Enabled || rec.UpdateAdded {
		t.Fatalf("update changed an off setting: %+v", rec)
	}
	if got := serviceState(app, "svc"); got != svcStopped {
		t.Fatalf("state = %q, want stopped", got)
	}
}

// Row 4: a module with a service and no record (copied in by hand) is found
// but never started, at manager start or on listing.
func TestServiceFoundOnDiskIsNotEnabled(t *testing.T) {
	app := newServicesApp(t)
	dir := plantServiceModule(t, app.basePath, "utilities", "sideload", `{"exec":"service.sh"}`, heartbeatScript)

	app.services.StartAll()
	list := app.services.List()
	if len(list) != 1 || list[0].ID != "sideload" || list[0].State != svcNotEnabled {
		t.Fatalf("list = %+v, want sideload not enabled", list)
	}
	time.Sleep(150 * time.Millisecond)
	if _, err := os.Stat(filepath.Join(dir, "runs.txt")); err == nil {
		t.Fatal("a service with no record was started")
	}
	if _, ok := recordOf(t, app, "sideload"); ok {
		t.Fatal("listing wrote a record")
	}

	// Updating such a module through the manager does not turn it on either.
	rs := newReleaseServer(t, "sideload")
	rs.publish(t, "sideload", "2.0.0", true)
	app.catalogSvc.catalog.Modules = []CatalogModule{catalogEntry("sideload")}
	if err := app.installModule(app.findCatalogModule("sideload")); err != nil {
		t.Fatal(err)
	}
	if got := serviceState(app, "sideload"); got != svcNotEnabled {
		t.Fatalf("after update: %q, want not enabled", got)
	}
}

// Rows 5 and 6: disable stops it and it stays off across a manager restart;
// enable records it on and starts it.
func TestServiceDisableAndEnable(t *testing.T) {
	app := newServicesApp(t)
	plantServiceModule(t, app.basePath, "utilities", "toggle", `{"exec":"service.sh"}`, heartbeatScript)
	if err := app.services.Enable("toggle"); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "toggle", svcRunning)
	info, _ := app.services.Info("toggle")

	if err := app.services.Disable("toggle"); err != nil {
		t.Fatal(err)
	}
	if got := serviceState(app, "toggle"); got != svcStopped {
		t.Fatalf("state = %q, want stopped", got)
	}
	if processAlive(info.PID) {
		t.Fatal("process still running after disable")
	}

	// A new manager (a reboot) does not start it.
	next := newTrackedServiceManager(t, app.basePath)
	next.StartAll()
	time.Sleep(150 * time.Millisecond)
	if next.isSupervised("toggle") {
		t.Fatal("a disabled service started at manager start")
	}

	if err := app.services.Enable("toggle"); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "toggle", svcRunning)
}

// Row 7: uninstall stops the service and removes its record.
func TestServiceUninstallStopsAndForgets(t *testing.T) {
	rs := newReleaseServer(t, "svc")
	rs.publish(t, "svc", "1.0.0", true)
	app := newServicesApp(t, catalogEntry("svc"))
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "svc", svcRunning)
	info, _ := app.services.Info("svc")

	if err := app.uninstallModule("svc"); err != nil {
		t.Fatal(err)
	}
	if _, ok := recordOf(t, app, "svc"); ok {
		t.Fatal("record kept after uninstall")
	}
	if processAlive(info.PID) {
		t.Fatal("process still running after uninstall")
	}
	if len(app.services.List()) != 0 {
		t.Fatalf("list after uninstall = %+v", app.services.List())
	}
	for _, p := range []string{app.services.logPath("svc"), app.services.pidPath("svc")} {
		if _, err := os.Lstat(p); !os.IsNotExist(err) {
			t.Errorf("%s still there after uninstall (err %v)", p, err)
		}
	}
}

// Row 8: a module removed from disk by other means is stopped when the
// manager notices (on listing), and its record is kept.
func TestServiceModuleRemovedByHandIsStoppedRecordKept(t *testing.T) {
	app := newServicesApp(t)
	dir := plantServiceModule(t, app.basePath, "utilities", "gone", `{"exec":"service.sh"}`, heartbeatScript)
	if err := app.services.Enable("gone"); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "gone", svcRunning)
	info, _ := app.services.Info("gone")

	if err := os.RemoveAll(dir); err != nil {
		t.Fatal(err)
	}
	list := app.services.List()
	if len(list) != 1 || list[0].State != svcMissing {
		t.Fatalf("list = %+v, want gone missing", list)
	}
	waitUntil(t, "stopped", 5*time.Second, func() bool { return !processAlive(info.PID) })
	if rec, ok := recordOf(t, app, "gone"); !ok || !rec.Enabled {
		t.Fatalf("record = %+v (present %v); it must be kept", rec, ok)
	}
}

// An update that drops the service removes its record and stops it.
func TestServiceUpdateThatRemovesService(t *testing.T) {
	rs := newReleaseServer(t, "svc")
	rs.publish(t, "svc", "1.0.0", true)
	app := newServicesApp(t, catalogEntry("svc"))
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "svc", svcRunning)
	rs.publish(t, "svc", "2.0.0", false)
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	if _, ok := recordOf(t, app, "svc"); ok {
		t.Fatal("record kept for a service the module no longer declares")
	}
	if app.services.isSupervised("svc") {
		t.Fatal("still supervised")
	}
}

// An update clears "failed": the new version gets a fresh start.
func TestServiceUpdateClearsFailed(t *testing.T) {
	rs := newReleaseServer(t, "svc")
	rs.mu.Lock()
	rs.version = "1.0.0"
	files := serviceModuleFiles("svc", "1.0.0", true)
	files["service.sh"] = "#!/bin/sh\nexit 1\n"
	rs.tarball = buildTarball(t, "svc", files)
	rs.mu.Unlock()
	app := newServicesApp(t, catalogEntry("svc"))
	app.services.clock = newSvcFakeClock()
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "svc", svcFailed)

	app.services.clock = realClock{}
	rs.publish(t, "svc", "1.1.0", true)
	if err := app.installModule(app.findCatalogModule("svc")); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "svc", svcRunning)
}

// The tarball upload path follows the same rules as a catalog install.
func TestServiceCustomTarballInstallRecordsOn(t *testing.T) {
	app := newServicesApp(t)
	tmpl, err := loadTemplates()
	if err != nil {
		t.Fatal(err)
	}
	app.tmpl = tmpl

	w := postTarball(t, app, buildTarball(t, "custom", serviceModuleFiles("custom", "1.0.0", true)))

	if loc := w.Header().Get("Location"); !strings.Contains(loc, "Installed+custom") ||
		!strings.Contains(loc, "background+service") {
		t.Fatalf("Location = %q, want the install flash with the service note", loc)
	}
	if rec, ok := recordOf(t, app, "custom"); !ok || !rec.Enabled {
		t.Fatalf("record = %+v (present %v), want enabled", rec, ok)
	}
	waitState(t, app, "custom", svcRunning)
}

// The record of a module removed by hand stays until the user removes it:
// Disable on a missing module removes the record.
func TestServiceDisableForgetsMissingModule(t *testing.T) {
	app := newServicesApp(t)
	dir := plantServiceModule(t, app.basePath, "utilities", "gone", `{"exec":"service.sh"}`, heartbeatScript)
	if err := app.services.Enable("gone"); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "gone", svcRunning)
	os.RemoveAll(dir)
	if err := app.services.Disable("gone"); err != nil {
		t.Fatal(err)
	}
	if _, ok := recordOf(t, app, "gone"); ok {
		t.Fatal("record kept after the user removed it")
	}
	if len(app.services.List()) != 0 {
		t.Fatalf("list = %+v", app.services.List())
	}
}

// A service refused at install (here for an id that is no use as a file name)
// gets no record and no log or pid file.
func TestServiceRefusedAtInstallGetsNoRecord(t *testing.T) {
	app := newServicesApp(t)
	pre := app.services.BeforeInstall("Bad.ID", false, false)
	plantServiceModule(t, app.basePath, "utilities", "Bad.ID", `{"exec":"service.sh"}`, heartbeatScript)
	app.services.AfterInstall("Bad.ID", pre, true)
	if _, ok := recordOf(t, app, "Bad.ID"); ok {
		t.Fatal("a refused service got a record")
	}
	if err := app.services.Enable("Bad.ID"); err == nil {
		t.Fatal("a refused service was enabled")
	}
	if entries, _ := os.ReadDir(filepath.Join(app.basePath, "services")); len(entries) != 0 {
		t.Fatalf("files written for a refused service: %v", entries)
	}
}

// An unreadable services.json at manager start leaves running services
// alone, starts nothing, and says so.
func TestServiceCorruptRecordsLeaveRunningServicesAlone(t *testing.T) {
	app := newServicesApp(t)
	m := app.services
	keep := plantServiceModule(t, app.basePath, "utilities", "keepme", `{"exec":"service.sh"}`,
		"#!/bin/sh\nwhile true; do sleep 0.05; done\n")
	other := plantServiceModule(t, app.basePath, "utilities", "other", `{"exec":"service.sh"}`, heartbeatScript)
	old := startDetachedService(t, app.basePath, "keepme", filepath.Join(keep, "service.sh"))
	if err := os.WriteFile(serviceRecordsPath(app.basePath), []byte("{not json"), 0o644); err != nil {
		t.Fatal(err)
	}
	m.StartAll()
	time.Sleep(700 * time.Millisecond)
	if !processAlive(old.Process.Pid) {
		t.Fatal("an unreadable services.json stopped a running service")
	}
	if _, err := os.Stat(filepath.Join(other, "runs.txt")); err == nil {
		t.Fatal("a service was started without readable records")
	}
	for _, info := range m.List() {
		if !strings.Contains(info.Error, "services.json") {
			t.Errorf("%s: error %q does not mention services.json", info.ID, info.Error)
		}
	}
}

// multiReleaseServer serves release.json and a tarball for user/<id>.
type multiReleaseServer struct {
	srv      *httptest.Server
	mu       sync.Mutex
	tarballs map[string][]byte
}

func newMultiReleaseServer(t *testing.T) *multiReleaseServer {
	t.Helper()
	rs := &multiReleaseServer{tarballs: map[string][]byte{}}
	rs.srv = httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		rs.mu.Lock()
		defer rs.mu.Unlock()
		parts := strings.Split(strings.Trim(r.URL.Path, "/"), "/")
		switch {
		case len(parts) == 4 && parts[0] == "user" && parts[3] == "release.json":
			io.WriteString(w, `{"version":"1.0.0","download_url":"`+rs.srv.URL+`/dl/`+parts[1]+`"}`)
		case len(parts) == 2 && parts[0] == "dl" && rs.tarballs[parts[1]] != nil:
			w.Write(rs.tarballs[parts[1]])
		default:
			http.NotFound(w, r)
		}
	}))
	t.Cleanup(rs.srv.Close)
	old := rawGitHubBase
	rawGitHubBase = rs.srv.URL
	t.Cleanup(func() { rawGitHubBase = old })
	return rs
}

func (rs *multiReleaseServer) publish(t *testing.T, id string, withService bool) {
	rs.mu.Lock()
	defer rs.mu.Unlock()
	rs.tarballs[id] = buildTarball(t, id, serviceModuleFiles(id, "1.0.0", withService))
}

func repoEntry(id string, deps ...string) CatalogModule {
	e := catalogEntry(id)
	e.GithubRepo = "user/" + id
	e.RequiresModules = deps
	return e
}

// A dependency's service starts off, whether an update or a first install
// pulled it in: only the module the user chose is switched on. It shows as
// "found, not enabled", with Enable.
func TestServiceDependencyOfUpdateIsOff(t *testing.T) {
	rs := newMultiReleaseServer(t)
	rs.publish(t, "parent", false)
	rs.publish(t, "dep", true)
	app := newServicesApp(t, repoEntry("parent"), repoEntry("dep"))
	if err := app.installModule(app.findCatalogModule("parent")); err != nil {
		t.Fatal(err)
	}
	// The update adds the dependency.
	app.catalogSvc.catalog.Modules = []CatalogModule{repoEntry("parent", "dep"), repoEntry("dep")}
	if err := app.installModule(app.findCatalogModule("parent")); err != nil {
		t.Fatal(err)
	}
	assertDependencyOff(t, app)
}

func TestServiceDependencyOfFirstInstallIsOff(t *testing.T) {
	rs := newMultiReleaseServer(t)
	rs.publish(t, "parent", true)
	rs.publish(t, "dep", true)
	app := newServicesApp(t, repoEntry("parent", "dep"), repoEntry("dep"))
	if err := app.installModule(app.findCatalogModule("parent")); err != nil {
		t.Fatal(err)
	}
	assertDependencyOff(t, app)
	// The module the user chose is on.
	if rec, ok := recordOf(t, app, "parent"); !ok || !rec.Enabled {
		t.Fatalf("parent record = %+v (present %v), want on", rec, ok)
	}
	waitState(t, app, "parent", svcRunning)
}

func assertDependencyOff(t *testing.T, app *App) {
	t.Helper()
	if rec, ok := recordOf(t, app, "dep"); ok {
		t.Fatalf("dep got a record %+v; a dependency's service starts off", rec)
	}
	time.Sleep(150 * time.Millisecond)
	if app.services.isSupervised("dep") {
		t.Fatal("the dependency's service started")
	}
	if got := serviceState(app, "dep"); got != svcNotEnabled {
		t.Errorf("dep state = %q, want %q", got, svcNotEnabled)
	}
}

// A switch made while an update is changing a module's files waits for the
// update to finish, so a service never starts on half-replaced files.
func TestServiceActionWaitsForUpdate(t *testing.T) {
	app := newServicesApp(t)
	plantServiceModule(t, app.basePath, "utilities", "busy", `{"exec":"service.sh"}`, heartbeatScript)
	pre := app.services.BeforeInstall("busy", true, false)
	done := make(chan error, 1)
	go func() { done <- app.services.Enable("busy") }()
	time.Sleep(200 * time.Millisecond)
	select {
	case err := <-done:
		t.Fatalf("Enable returned (%v) while an update held the module", err)
	default:
	}
	if app.services.isSupervised("busy") {
		t.Fatal("the service started during the update")
	}
	app.services.AfterInstall("busy", pre, true)
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("Enable never ran after the update")
	}
	waitState(t, app, "busy", svcRunning)
}

// Enable and Disable racing each other end with the record and the process
// agreeing.
func TestServiceEnableDisableRaceAgrees(t *testing.T) {
	app := newServicesApp(t)
	plantServiceModule(t, app.basePath, "utilities", "racy", `{"exec":"service.sh"}`, heartbeatScript)
	for i := 0; i < 20; i++ {
		var wg sync.WaitGroup
		wg.Add(2)
		go func() { defer wg.Done(); app.services.Enable("racy") }()
		go func() { defer wg.Done(); app.services.Disable("racy") }()
		wg.Wait()
		rec, _ := recordOf(t, app, "racy")
		if sup := app.services.isSupervised("racy"); sup != rec.Enabled {
			t.Fatalf("round %d: record enabled=%v but supervised=%v", i, rec.Enabled, sup)
		}
	}
}
