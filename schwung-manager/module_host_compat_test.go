package main

// A module's own min_host_version is checked on every install path, after
// unpacking and before anything is renamed into place (#643).

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"mime/multipart"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// tarballWithModuleJSON builds <id>/module.json (with the given content) and
// <id>/ui.js, the shape a release ships.
func tarballWithModuleJSON(t *testing.T, id, moduleJSON string) []byte {
	t.Helper()
	var buf bytes.Buffer
	gz := gzip.NewWriter(&buf)
	tw := tar.NewWriter(gz)
	files := []struct{ name, body string }{
		{id + "/module.json", moduleJSON},
		{id + "/ui.js", "// new\n"},
	}
	if err := tw.WriteHeader(&tar.Header{Name: id + "/", Typeflag: tar.TypeDir, Mode: 0755}); err != nil {
		t.Fatal(err)
	}
	for _, f := range files {
		if err := tw.WriteHeader(&tar.Header{Name: f.name, Typeflag: tar.TypeReg, Mode: 0644,
			Size: int64(len(f.body))}); err != nil {
			t.Fatal(err)
		}
		if _, err := tw.Write([]byte(f.body)); err != nil {
			t.Fatal(err)
		}
	}
	if err := tw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := gz.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func setHostVersion(t *testing.T, app *App, v string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Join(app.basePath, "host"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(app.basePath, "host", "version.txt"), []byte(v+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
}

func TestModuleJSONMinHost(t *testing.T) {
	cases := map[string]string{
		`{"id":"x","min_host_version":"1.9.0"}`:   "1.9.0",
		`{"id":"x","min_host_version":" 2.0.0 "}`: "2.0.0",
		`{"id":"x"}`:                                   "",
		`{"id":"x","min_host_version":2}`:              "",
		`{"boot_target":{"min_host_version":"9.0.0"}}`: "",
		`not json`: "",
	}
	for in, want := range cases {
		if got := moduleJSONMinHost([]byte(in)); got != want {
			t.Errorf("moduleJSONMinHost(%s) = %q, want %q", in, got, want)
		}
	}
}

// The catalog install's staging check: a refused update leaves the installed
// copy exactly as it was, and no staging directory behind.
func TestCatalogStagingRefusesNewerHostAndKeepsInstalled(t *testing.T) {
	app := newTestApp(t, "1.9.4")
	tarPath := filepath.Join(t.TempDir(), "m.tar.gz")
	if err := os.WriteFile(tarPath, tarballWithModuleJSON(t, "mod",
		`{"id":"mod","min_host_version":"1.10.0"}`), 0o644); err != nil {
		t.Fatal(err)
	}
	dest := t.TempDir()
	writeFile(t, filepath.Join(dest, "mod/module.json"), `{"id":"mod","version":"0.1.0"}`)
	writeFile(t, filepath.Join(dest, "mod/ui.js"), "// old\n")

	_, err := extractTarballAtomicallyChecked(tarPath, dest, false, app.checkStagedModulesHostCompat)
	if err == nil {
		t.Fatal("an update needing host 1.10.0 installed on 1.9.4")
	}
	if !strings.Contains(err.Error(), "1.10.0") || !strings.Contains(err.Error(), "1.9.4") {
		t.Errorf("error should name both versions: %v", err)
	}
	if b, _ := os.ReadFile(filepath.Join(dest, "mod/ui.js")); string(b) != "// old\n" {
		t.Errorf("refused update replaced ui.js: %q", b)
	}
	entries, _ := os.ReadDir(dest)
	for _, e := range entries {
		if strings.HasPrefix(e.Name(), ".staging-") {
			t.Errorf("staging dir left behind: %s", e.Name())
		}
	}

	// Same tarball on a new-enough host installs.
	setHostVersion(t, app, "1.10.0")
	if _, err := extractTarballAtomicallyChecked(tarPath, dest, false, app.checkStagedModulesHostCompat); err != nil {
		t.Fatalf("install on 1.10.0 refused: %v", err)
	}
	if b, _ := os.ReadFile(filepath.Join(dest, "mod/ui.js")); string(b) != "// new\n" {
		t.Errorf("allowed update did not land: %q", b)
	}
}

// The catalog install goes through the checked extract with the staging check.
func TestCatalogInstallUsesStagingCheck(t *testing.T) {
	src, err := os.ReadFile("main.go")
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(src), "extractTarballAtomicallyChecked(tmpPath, categoryDir, false,\n\t\tapp.checkStagedModulesHostCompat)") {
		t.Error("installModuleWithDeps no longer checks the module's own min_host_version before the rename")
	}
}

func TestCustomInstallGitHubRefusesNewerHost(t *testing.T) {
	tb := tarballWithModuleJSON(t, "solo", `{"id":"solo","component_type":"audio_fx","min_host_version":"9.0.0"}`)
	newFakeGitHub(t, withBase(`{"version":"1.0.0","download_url":"BASE/dl/solo.tar.gz"}`),
		map[string][]byte{"solo": tb})
	app := newCustomInstallApp(t)
	setHostVersion(t, app, "1.9.4")

	w := postCustomInstall(app, githubForm(""))
	loc := w.Header().Get("Location")
	if !strings.Contains(loc, "Install+refused") || !strings.Contains(loc, "9.0.0") {
		t.Fatalf("Location = %q, want a refusal naming 9.0.0", loc)
	}
	if !strings.Contains(loc, "flash_type="+flashError) {
		t.Errorf("refusal not flashed as an error: %q", loc)
	}
	if _, err := os.Stat(filepath.Join(app.basePath, "modules", "audio_fx", "solo")); err == nil {
		t.Error("refused module was installed")
	}
}

func TestCustomInstallGitHubAllowsWhenHostNewEnough(t *testing.T) {
	tb := tarballWithModuleJSON(t, "solo", `{"id":"solo","component_type":"audio_fx","min_host_version":"1.9.0"}`)
	newFakeGitHub(t, withBase(`{"version":"1.0.0","download_url":"BASE/dl/solo.tar.gz"}`),
		map[string][]byte{"solo": tb})
	app := newCustomInstallApp(t)
	setHostVersion(t, app, "1.9.4")

	w := postCustomInstall(app, githubForm(""))
	if loc := w.Header().Get("Location"); !strings.Contains(loc, "Installed+solo") {
		t.Fatalf("Location = %q, want the install success flash", loc)
	}
	assertInstalled(t, app, "audio_fx", "solo")
}

func TestCustomInstallTarballRefusesNewerHost(t *testing.T) {
	app := newCustomInstallApp(t)
	setHostVersion(t, app, "1.9.4")
	// An older copy is installed; the refused upload must leave it alone.
	writeFile(t, filepath.Join(app.basePath, "modules/tools/tool1/module.json"),
		`{"id":"tool1","component_type":"tool"}`)
	writeFile(t, filepath.Join(app.basePath, "modules/tools/tool1/ui.js"), "// old\n")

	var body bytes.Buffer
	mw := multipart.NewWriter(&body)
	mw.WriteField("source", "tarball")
	fw, err := mw.CreateFormFile("file", "tool1.tar.gz")
	if err != nil {
		t.Fatal(err)
	}
	fw.Write(tarballWithModuleJSON(t, "tool1",
		`{"id":"tool1","component_type":"tool","min_host_version":"2.0.0"}`))
	mw.Close()
	r := httptest.NewRequest(http.MethodPost, "/modules/install-custom", &body)
	r.Header.Set("Content-Type", mw.FormDataContentType())
	w := httptest.NewRecorder()
	app.handleCustomInstall(w, r)

	if loc := w.Header().Get("Location"); !strings.Contains(loc, "Install+refused") {
		t.Fatalf("Location = %q, want a refusal", loc)
	}
	if b, _ := os.ReadFile(filepath.Join(app.basePath, "modules/tools/tool1/ui.js")); string(b) != "// old\n" {
		t.Errorf("refused upload replaced the installed ui.js: %q", b)
	}
}
