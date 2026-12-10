package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// plantServiceModule writes modules/<subdir>/<id>/module.json with the given
// raw service block ("" for none) and, when script is non-empty, service.sh.
func plantServiceModule(t *testing.T, base, subdir, id, serviceBlock, script string) string {
	t.Helper()
	dir := filepath.Join(base, "modules", subdir, id)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	block := ""
	if serviceBlock != "" {
		block = `,"service":` + serviceBlock
	}
	manifest := `{"id":"` + id + `","name":"` + id + ` name","version":"1.0.0","component_type":"utility"` + block + `}`
	if err := os.WriteFile(filepath.Join(dir, "module.json"), []byte(manifest), 0o644); err != nil {
		t.Fatal(err)
	}
	if script != "" {
		if err := os.WriteFile(filepath.Join(dir, "service.sh"), []byte(script), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	return dir
}

func TestParseServiceBlock(t *testing.T) {
	base := t.TempDir()
	ok := plantServiceModule(t, base, "utilities", "svc", `{"exec":"service.sh"}`, "#!/bin/sh\n")
	d := parseServiceDecl(filepath.Join(ok, "module.json"), ok)
	if d == nil || d.Err != nil {
		t.Fatalf("valid block: %+v", d)
	}
	want, _ := filepath.EvalSymlinks(filepath.Join(ok, "service.sh"))
	got, _ := filepath.EvalSymlinks(d.ExecAbs)
	if got != want {
		t.Errorf("ExecAbs = %q, want %q", d.ExecAbs, want)
	}
	if d.ID != "svc" || d.Name != "svc name" {
		t.Errorf("id/name = %q/%q", d.ID, d.Name)
	}

	none := plantServiceModule(t, base, "utilities", "plain", "", "")
	if d := parseServiceDecl(filepath.Join(none, "module.json"), none); d != nil {
		t.Errorf("module without a service block parsed as %+v", d)
	}

	cases := map[string]struct{ block, wantErr string }{
		"absolute":      {`{"exec":"/bin/sh"}`, "relative"},
		"escapes":       {`{"exec":"../x.sh"}`, "leave"},
		"empty":         {`{"exec":""}`, "empty"},
		"missing file":  {`{"exec":"nope.sh"}`, "not found"},
		"extra options": {`{"exec":"service.sh","args":["-v"]}`, "args"},
		"not an object": {`"service.sh"`, "object"},
	}
	for name, tc := range cases {
		t.Run(name, func(t *testing.T) {
			dir := plantServiceModule(t, t.TempDir(), "utilities", "bad", tc.block, "#!/bin/sh\n")
			d := parseServiceDecl(filepath.Join(dir, "module.json"), dir)
			if d == nil || d.Err == nil {
				t.Fatalf("block %s accepted: %+v", tc.block, d)
			}
			if !strings.Contains(d.Err.Error(), tc.wantErr) {
				t.Errorf("error %q does not mention %q", d.Err, tc.wantErr)
			}
			if !strings.Contains(d.Err.Error(), "service") {
				t.Errorf("error %q does not name the service block", d.Err)
			}
		})
	}
}

// A symlink inside the module that points outside it is refused, the same
// as for a boot target.
func TestParseServiceBlockRefusesSymlinkOut(t *testing.T) {
	dir := plantServiceModule(t, t.TempDir(), "utilities", "sneaky", `{"exec":"service.sh"}`, "")
	if err := os.Symlink("/bin/sh", filepath.Join(dir, "service.sh")); err != nil {
		t.Fatal(err)
	}
	d := parseServiceDecl(filepath.Join(dir, "module.json"), dir)
	if d == nil || d.Err == nil || !strings.Contains(d.Err.Error(), "outside") {
		t.Fatalf("symlink out of the module accepted: %+v", d)
	}
}

func TestScanServicesFindsEveryCategory(t *testing.T) {
	base := t.TempDir()
	plantServiceModule(t, base, "utilities", "a", `{"exec":"service.sh"}`, "#!/bin/sh\n")
	plantServiceModule(t, base, "tools", "b", `{"exec":"service.sh"}`, "#!/bin/sh\n")
	plantServiceModule(t, base, "audio_fx", "c", "", "")
	plantServiceModule(t, base, "tools", "Bad_ID", `{"exec":"service.sh"}`, "#!/bin/sh\n")

	got := scanServices(base)
	if got["a"] == nil || got["b"] == nil {
		t.Fatalf("services not found: %v", got)
	}
	if got["c"] != nil {
		t.Error("a module without a service block was listed")
	}
	if d := got["Bad_ID"]; d == nil || d.Err == nil {
		t.Errorf("an id unusable as a file name must be listed as refused, got %+v", d)
	}
}

// Reading the service list never changes files; the exec bit is added only
// when the service starts.
func TestServiceListDoesNotChmod(t *testing.T) {
	m, base := newTestServiceManager(t, newSvcFakeClock())
	dir := plantServiceModule(t, base, "utilities", "noexec", `{"exec":"service.sh"}`, "")
	script := filepath.Join(dir, "service.sh")
	if err := os.WriteFile(script, []byte("#!/bin/sh\nexit 0\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	scanServices(base)
	m.List()
	m.Info("noexec")
	if info, _ := os.Stat(script); info.Mode().Perm() != 0o644 {
		t.Fatalf("listing changed the mode to %v", info.Mode().Perm())
	}
	if d := scanServices(base)["noexec"]; d == nil || d.Err != nil {
		t.Fatalf("a non-executable exec must still list as a valid service: %+v", d)
	}
	if err := m.Start("noexec"); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "exited", 5*time.Second, func() bool { return m.stateOf("noexec") == "exited" })
	if info, _ := os.Stat(script); info.Mode().Perm()&0o111 == 0 {
		t.Error("start did not make the exec executable")
	}
}
