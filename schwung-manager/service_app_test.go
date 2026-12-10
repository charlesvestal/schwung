package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func newServiceAPIApp(t *testing.T) (*App, http.Handler) {
	t.Helper()
	app, _ := newLoginTestApp(t)
	app.services = newTrackedServiceManager(t, app.basePath)
	app.services.stopTimeout = 500 * time.Millisecond
	mux := http.NewServeMux()
	app.registerServiceRoutes(mux)
	return app, buildHandler(app, mux, []string{"/data/UserData"})
}

const fromDevice = "127.0.0.1:50000"
const fromNetwork = "192.168.1.20:50000"

func TestServiceAPIListAndActionsFromDevice(t *testing.T) {
	app, h := newServiceAPIApp(t)
	plantServiceModule(t, app.basePath, "utilities", "api", `{"exec":"service.sh"}`, heartbeatScript)

	rec := wired(h, httptest.NewRequest("GET", "/api/services", nil), fromDevice)
	if rec.Code != http.StatusOK {
		t.Fatalf("GET /api/services = %d %s", rec.Code, rec.Body)
	}
	var list []map[string]any
	if err := json.Unmarshal(rec.Body.Bytes(), &list); err != nil {
		t.Fatal(err)
	}
	if len(list) != 1 {
		t.Fatalf("list = %v", list)
	}
	for _, key := range []string{"id", "name", "state", "restarts", "enabled", "update_added"} {
		if _, ok := list[0][key]; !ok {
			t.Errorf("list entry lacks %q: %v", key, list[0])
		}
	}
	if list[0]["state"] != svcNotEnabled {
		t.Errorf("state = %v", list[0]["state"])
	}

	// The installer's request: a bare POST from the device, no token, no CSRF.
	rec = wired(h, httptest.NewRequest("POST", "/api/services/api/enable", nil), fromDevice)
	if rec.Code != http.StatusOK {
		t.Fatalf("enable from the device = %d %s", rec.Code, rec.Body)
	}
	waitState(t, app, "api", svcRunning)

	rec = wired(h, httptest.NewRequest("POST", "/api/services/api/restart", nil), fromDevice)
	if rec.Code != http.StatusOK {
		t.Fatalf("restart = %d %s", rec.Code, rec.Body)
	}
	waitState(t, app, "api", svcRunning)

	rec = wired(h, httptest.NewRequest("POST", "/api/services/api/disable", nil), fromDevice)
	if rec.Code != http.StatusOK {
		t.Fatalf("disable = %d %s", rec.Code, rec.Body)
	}
	if s := serviceState(app, "api"); s != svcStopped {
		t.Errorf("state after disable = %q", s)
	}

	for path, want := range map[string]int{
		"/api/services/nope/enable":  http.StatusNotFound,
		"/api/services/api/frobnick": http.StatusNotFound,
		"/api/services/api/restart":  http.StatusConflict, // disabled
	} {
		rec = wired(h, httptest.NewRequest("POST", path, nil), fromDevice)
		if rec.Code != want {
			t.Errorf("POST %s = %d, want %d", path, rec.Code, want)
		}
	}
}

// From the network the API sits behind sign-in like everything else.
func TestServiceAPINeedsSignInFromNetwork(t *testing.T) {
	app, h := newServiceAPIApp(t)
	plantServiceModule(t, app.basePath, "utilities", "api", `{"exec":"service.sh"}`, heartbeatScript)
	rec := wired(h, httptest.NewRequest("POST", "/api/services/api/enable", nil), fromNetwork)
	if rec.Code == http.StatusOK {
		t.Fatal("enable from the network without sign-in succeeded")
	}
	if _, ok := recordOf(t, app, "api"); ok {
		t.Fatal("a refused request wrote a record")
	}
	rec = wired(h, httptest.NewRequest("GET", "/api/services", nil), fromNetwork)
	if rec.Code == http.StatusOK {
		t.Fatal("list from the network without sign-in succeeded")
	}
}

// The module page's form posts redirect back to the page with a flash.
func TestServiceFormActionRedirects(t *testing.T) {
	app, _ := newServiceAPIApp(t)
	plantServiceModule(t, app.basePath, "utilities", "form", `{"exec":"service.sh"}`, heartbeatScript)
	r := httptest.NewRequest("POST", "/modules/form/service/enable", nil)
	r.SetPathValue("id", "form")
	r.SetPathValue("action", "enable")
	w := httptest.NewRecorder()
	app.handleModuleServiceAction(w, r)
	if w.Code != http.StatusSeeOther || !strings.HasPrefix(w.Header().Get("Location"), "/modules/form?flash=") {
		t.Fatalf("= %d %q", w.Code, w.Header().Get("Location"))
	}
	waitState(t, app, "form", svcRunning)
}

func renderModuleDetail(t *testing.T, app *App, id string) string {
	t.Helper()
	r := httptest.NewRequest("GET", "/modules/"+id, nil)
	r.SetPathValue("id", id)
	w := httptest.NewRecorder()
	app.handleModuleDetail(w, r)
	if w.Code != http.StatusOK {
		t.Fatalf("module page = %d", w.Code)
	}
	return w.Body.String()
}

// The module page renders each state with the right words and controls.
func TestModulePageServiceStates(t *testing.T) {
	app, _ := newServiceAPIApp(t)
	app.catalogSvc = &CatalogService{catalog: &Catalog{}, fetched: time.Now()}
	app.services.clock = newSvcFakeClock()
	plantServiceModule(t, app.basePath, "utilities", "page", `{"exec":"service.sh"}`,
		"#!/bin/sh\necho hello-from-service\nwhile true; do sleep 0.05; done\n")

	type check struct {
		name     string
		setup    func()
		want     []string
		wantNone []string
	}
	checks := []check{
		{"not enabled", func() {},
			[]string{"Background service", "Service found, not enabled", `action="/modules/page/service/enable"`},
			[]string{`/service/disable"`}},
		{"update adds", func() {
			saveServiceRecords(app.basePath, serviceRecords{"page": {UpdateAdded: true}})
		}, []string{`<p class="notice-warn" role="alert">This update adds a background service`, `/service/enable"`}, nil},
		{"running", func() {
			if err := app.services.Enable("page"); err != nil {
				t.Fatal(err)
			}
			waitState(t, app, "page", svcRunning)
			waitUntil(t, "log line", 5*time.Second, func() bool {
				b, _ := os.ReadFile(filepath.Join(app.basePath, "services", "page.log"))
				return strings.Contains(string(b), "hello-from-service")
			})
		}, []string{"Running since", `/service/disable"`, `/service/restart"`, "hello-from-service"},
			[]string{"Service found, not enabled", "This update adds a background service"}},
		{"stopped", func() {
			if err := app.services.Disable("page"); err != nil {
				t.Fatal(err)
			}
		}, []string{"Stopped", `/service/enable"`}, []string{`/service/disable"`}},
	}
	for _, c := range checks {
		c.setup()
		body := renderModuleDetail(t, app, "page")
		for _, w := range c.want {
			if !strings.Contains(body, w) {
				t.Errorf("%s: page lacks %q", c.name, w)
			}
		}
		for _, w := range c.wantNone {
			if strings.Contains(body, w) {
				t.Errorf("%s: page has %q", c.name, w)
			}
		}
	}

	// failed, exited and invalid
	os.WriteFile(filepath.Join(app.findModuleDir("page"), "service.sh"), []byte("#!/bin/sh\nexit 2\n"), 0o755)
	if err := app.services.Enable("page"); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "page", svcFailed)
	body := renderModuleDetail(t, app, "page")
	for _, w := range []string{"Failed", "crashed 5 times", `/service/restart"`} {
		if !strings.Contains(body, w) {
			t.Errorf("failed: page lacks %q", w)
		}
	}

	os.WriteFile(filepath.Join(app.findModuleDir("page"), "service.sh"), []byte("#!/bin/sh\nexit 0\n"), 0o755)
	if err := app.services.Restart("page"); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "page", svcExited)
	if body := renderModuleDetail(t, app, "page"); !strings.Contains(body, "Exited") {
		t.Error("exited: page lacks Exited")
	}

	os.WriteFile(filepath.Join(app.findModuleDir("page"), "module.json"),
		[]byte(`{"id":"page","name":"page","service":{"exec":"/bin/sh"}}`), 0o644)
	body = renderModuleDetail(t, app, "page")
	if !strings.Contains(body, "refused") || !strings.Contains(body, "relative") {
		t.Error("invalid: page does not say why the service is refused")
	}
	if strings.Contains(body, `/service/enable"`) {
		t.Error("invalid: page offers Enable")
	}
}

// A module without a service shows no section.
func TestModulePageNoServiceSection(t *testing.T) {
	app, _ := newServiceAPIApp(t)
	app.catalogSvc = &CatalogService{catalog: &Catalog{}, fetched: time.Now()}
	plantServiceModule(t, app.basePath, "utilities", "plain", "", "")
	if body := renderModuleDetail(t, app, "plain"); strings.Contains(body, "Background service") {
		t.Error("module without a service shows the section")
	}
}

func TestSystemPageListsServices(t *testing.T) {
	app, _ := newServiceAPIApp(t)
	app.catalogSvc = &CatalogService{catalog: &Catalog{}, fetched: time.Now()}
	plantServiceModule(t, app.basePath, "utilities", "sysa", `{"exec":"service.sh"}`, heartbeatScript)
	plantServiceModule(t, app.basePath, "tools", "sysb", `{"exec":"service.sh"}`, heartbeatScript)
	if err := app.services.Enable("sysb"); err != nil {
		t.Fatal(err)
	}
	waitState(t, app, "sysb", svcRunning)

	w := httptest.NewRecorder()
	app.handleSystem(w, httptest.NewRequest("GET", "/system", nil))
	body := w.Body.String()
	for _, want := range []string{"Services", `href="/modules/sysa"`, `href="/modules/sysb"`,
		"Not enabled", "Running", "Restarts"} {
		if !strings.Contains(body, want) {
			t.Errorf("system page lacks %q", want)
		}
	}
}

// An id that is not a module id is refused by the API before it reaches a
// path.
func TestServiceAPIRefusesBadIDs(t *testing.T) {
	app, h := newServiceAPIApp(t)
	for _, id := range []string{"Bad.ID", "a%2F..%2Fb", "-x"} {
		rec := wired(h, httptest.NewRequest("POST", "/api/services/"+id+"/enable", nil), fromDevice)
		if rec.Code != http.StatusNotFound {
			t.Errorf("POST enable %q = %d, want 404", id, rec.Code)
		}
	}
	if _, err := os.Stat(filepath.Join(app.basePath, "services")); err == nil {
		t.Error("a refused id created the services folder")
	}
	if got := app.services.logPath("../x"); got != "" {
		t.Errorf("logPath for a bad id = %q, want empty", got)
	}
}
