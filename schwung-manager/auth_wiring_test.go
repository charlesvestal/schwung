package main

import (
	"html/template"
	"io"
	"log/slog"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// render() tells every page whether sign-in is switched off.
func TestRenderSaysWhenSignInIsOff(t *testing.T) {
	dir := t.TempDir()
	gate := NewAuthGate(NewMoveAuthClient("http://127.0.0.1:1"), filepath.Join(dir, "manager_auth_off"))
	clk := time.Unix(1_000_000, 0)
	gate.now = func() time.Time { return clk }
	app := &App{
		tmpl:   map[string]*template.Template{"t.html": template.Must(template.New("t.html").Parse("ok"))},
		logger: slog.New(slog.NewTextHandler(io.Discard, nil)),
		auth:   gate,
	}

	data := map[string]any{}
	app.render(httptest.NewRecorder(), httptest.NewRequest("GET", "/modules", nil), "t.html", data)
	if data["AuthOff"] != false {
		t.Errorf("AuthOff = %v with no file, want false", data["AuthOff"])
	}

	if err := os.WriteFile(gate.OffFile, nil, 0644); err != nil {
		t.Fatal(err)
	}
	clk = clk.Add(4 * time.Second) // past the 3 s memo
	data = map[string]any{}
	app.render(httptest.NewRecorder(), httptest.NewRequest("GET", "/modules", nil), "t.html", data)
	if data["AuthOff"] != true {
		t.Errorf("AuthOff = %v with the file present, want true", data["AuthOff"])
	}
}

// The base layout shows the banner when AuthOff is set.
func TestBaseLayoutHasSignInOffBanner(t *testing.T) {
	src, err := templatesFS.ReadFile("templates/base.html")
	if err != nil {
		t.Fatal(err)
	}
	s := string(src)
	if !strings.Contains(s, "{{if .AuthOff}}") || !strings.Contains(s, "manager_auth_off") {
		t.Error("base.html has no sign-in-off banner")
	}
}
