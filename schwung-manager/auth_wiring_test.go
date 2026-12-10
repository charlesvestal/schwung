package main

import (
	"bytes"
	"html/template"
	"io"
	"log/slog"
	"mime/multipart"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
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

// ---- The middleware chain, end to end ----
//
// Each piece has its own tests; these drive the chain main() serves,
// buildHandler, from a network address. Removing the gate, widening the
// exempt paths, moving CSRF outside the gate or trusting a forwarded
// address each fails here.

// newWiredHandler builds the chain over a mux that answers 200 "route" on
// every path, so a 200 means the request got through.
func newWiredHandler(t *testing.T) (http.Handler, *fakeMove) {
	t.Helper()
	app, f := newLoginTestApp(t)
	mux := http.NewServeMux()
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		w.Write([]byte("route"))
	})
	mux.HandleFunc("GET /login", app.handleLogin)
	return buildHandler(app, mux, []string{"/data/UserData"}), f
}

func wired(h http.Handler, req *http.Request, remote string) *httptest.ResponseRecorder {
	req.RemoteAddr = remote
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	return rec
}

func isLoginRedirect(rec *httptest.ResponseRecorder) bool {
	return rec.Code == http.StatusSeeOther &&
		strings.HasPrefix(rec.Header().Get("Location"), "/login?next=")
}

func TestWiringNetworkPagesNeedSignIn(t *testing.T) {
	h, _ := newWiredHandler(t)
	for _, p := range []string{"/files", "/files/", "/modules", "/loginfoo", "/login-x", "/"} {
		rec := wired(h, httptest.NewRequest("GET", p, nil), lan)
		if !isLoginRedirect(rec) {
			t.Errorf("GET %s from the network: status %d, Location %q; want a redirect to /login",
				p, rec.Code, rec.Header().Get("Location"))
		}
	}
	for _, p := range []string{"/api/modules", "/ws/remote-ui"} {
		if rec := wired(h, httptest.NewRequest("GET", p, nil), lan); rec.Code != http.StatusUnauthorized {
			t.Errorf("GET %s from the network: status %d, want 401", p, rec.Code)
		}
	}
}

// The sign-in gate is outside CSRF, so a body is never parsed for a request
// that is not signed in: a POST with neither a sign-in nor a CSRF token is
// refused by the gate. CSRF still applies to a signed-in POST.
func TestWiringPostWithoutTokensIsRefusedBySignIn(t *testing.T) {
	h, _ := newWiredHandler(t)
	rec := wired(h, httptest.NewRequest("POST", "/files/delete", nil), lan)
	if !isLoginRedirect(rec) {
		t.Errorf("POST /files/delete, no tokens: status %d, want the sign-in redirect", rec.Code)
	}

	// Signed in but no CSRF token: still refused.
	req := httptest.NewRequest("POST", "/files/delete", nil)
	req.Header.Set(moveTokenCookie, "good-token")
	if rec := wired(h, req, lan); rec.Code != http.StatusForbidden {
		t.Errorf("POST /files/delete, sign-in but no CSRF token: status %d, want 403", rec.Code)
	}

	// CSRF token but no sign-in: refused by the gate.
	req = httptest.NewRequest("POST", "/files/delete", nil)
	req.AddCookie(&http.Cookie{Name: "csrf_token", Value: "c"})
	req.Header.Set("X-CSRF-Token", "c")
	if rec := wired(h, req, lan); rec.Code == http.StatusOK {
		t.Error("POST /files/delete with a CSRF token and no sign-in reached the route")
	}

	// Both: through.
	req = httptest.NewRequest("POST", "/files/delete", nil)
	req.Header.Set(moveTokenCookie, "good-token")
	req.AddCookie(&http.Cookie{Name: "csrf_token", Value: "c"})
	req.Header.Set("X-CSRF-Token", "c")
	if rec := wired(h, req, lan); rec.Code != http.StatusOK {
		t.Errorf("POST /files/delete with sign-in and CSRF token: status %d, want 200", rec.Code)
	}
}

func TestWiringValidTokenGetsThrough(t *testing.T) {
	h, _ := newWiredHandler(t)
	req := httptest.NewRequest("GET", "/modules", nil)
	req.AddCookie(&http.Cookie{Name: moveTokenCookie, Value: "good-token"})
	if rec := wired(h, req, lan); rec.Code != http.StatusOK || rec.Body.String() != "route" {
		t.Errorf("GET /modules with a valid cookie: status %d, body %q", rec.Code, rec.Body.String())
	}
	req = httptest.NewRequest("GET", "/api/modules", nil)
	req.Header.Set(moveTokenCookie, "good-token")
	if rec := wired(h, req, lan); rec.Code != http.StatusOK {
		t.Errorf("GET /api/modules with a valid header: status %d, want 200", rec.Code)
	}
}

func TestWiringDeviceNeedsNoSignIn(t *testing.T) {
	h, _ := newWiredHandler(t)
	for _, addr := range []string{"127.0.0.1:5000", "[::1]:5000"} {
		if rec := wired(h, httptest.NewRequest("GET", "/modules", nil), addr); rec.Code != http.StatusOK {
			t.Errorf("GET /modules from %s: status %d, want 200", addr, rec.Code)
		}
		if rec := wired(h, httptest.NewRequest("POST", "/files/delete", nil), addr); rec.Code != http.StatusOK {
			t.Errorf("POST /files/delete from %s: status %d, want 200", addr, rec.Code)
		}
	}
}

func TestWiringForwardedAddressIsNotLocal(t *testing.T) {
	h, _ := newWiredHandler(t)
	for _, hdr := range []string{"X-Real-IP", "X-Forwarded-For"} {
		req := httptest.NewRequest("GET", "/modules", nil)
		req.Header.Set(hdr, "127.0.0.1")
		if rec := wired(h, req, lan); !isLoginRedirect(rec) {
			t.Errorf("%s: 127.0.0.1 from the network: status %d, want a redirect to /login", hdr, rec.Code)
		}
		req = httptest.NewRequest("POST", "/files/delete", nil)
		req.Header.Set(hdr, "127.0.0.1")
		if rec := wired(h, req, lan); rec.Code == http.StatusOK {
			t.Errorf("%s: 127.0.0.1 let a network POST through", hdr)
		}
	}
}

func TestWiringLoginPageIsOpen(t *testing.T) {
	h, _ := newWiredHandler(t)
	rec := wired(h, httptest.NewRequest("GET", "/login?next=%2Fmodules", nil), lan)
	if rec.Code != http.StatusOK {
		t.Errorf("GET /login from the network: status %d, want 200", rec.Code)
	}
	if !strings.Contains(rec.Header().Get("Set-Cookie"), "csrf_token=") {
		t.Error("GET /login set no csrf_token cookie; the login form could not post")
	}
	if rec.Header().Get("X-Frame-Options") != "DENY" {
		t.Error("security headers missing from the chain")
	}
}

func TestAuthExemptPath(t *testing.T) {
	for p, want := range map[string]bool{
		"/login": true, "/login/": true, "/login/code": true, "/static/x.css": true,
		"/loginfoo": false, "/login-x": false, "/logins": false, "/": false,
		"/modules": false, "/static": false,
	} {
		if got := authExemptPath(p); got != want {
			t.Errorf("authExemptPath(%q) = %v, want %v", p, got, want)
		}
	}
}

// main() must serve the chain these tests drive.
func TestMainServesBuildHandler(t *testing.T) {
	src, err := os.ReadFile("main.go")
	if err != nil {
		t.Fatal(err)
	}
	s := string(src)
	if !strings.Contains(s, "handler := buildHandler(app, mux, allowedRoots)") {
		t.Error("main() no longer builds its handler with buildHandler")
	}
	if strings.Count(s, "Handler:      handler,") < 1 {
		t.Error("main() does not serve the handler buildHandler returned")
	}
}

// A large multipart body from someone not signed in is refused before
// anything reads it.
func TestWiringUnsignedUploadIsNotParsed(t *testing.T) {
	h, _ := newWiredHandler(t)
	pr, pw := io.Pipe()
	mw := multipart.NewWriter(pw)
	var sent atomic.Int64
	go func() {
		defer pw.Close()
		fw, err := mw.CreateFormFile("file", "x.bin")
		if err != nil {
			return
		}
		chunk := make([]byte, 1<<20)
		for i := 0; i < 60; i++ {
			n, err := fw.Write(chunk)
			sent.Add(int64(n))
			if err != nil {
				break
			}
		}
		mw.Close()
		pw.Close()
	}()
	req := httptest.NewRequest("POST", "/files/upload", pr)
	req.Header.Set("Content-Type", mw.FormDataContentType())
	rec := wired(h, req, lan)
	pr.Close()
	if !isLoginRedirect(rec) {
		t.Errorf("status %d, want the sign-in redirect", rec.Code)
	}
	if n := sent.Load(); n > 8<<20 {
		t.Errorf("%d MB of an unsigned upload were read", n>>20)
	}
}

// Bodies are capped: small by default, large only on the upload routes.
func TestWiringBodyLimits(t *testing.T) {
	h, _ := newWiredHandler(t)
	post := func(path string, size int) int {
		req := httptest.NewRequest("POST", path, bytes.NewReader(make([]byte, size)))
		req.Header.Set("Content-Type", "application/octet-stream")
		req.Header.Set(moveTokenCookie, "good-token")
		req.AddCookie(&http.Cookie{Name: "csrf_token", Value: "c"})
		req.Header.Set("X-CSRF-Token", "c")
		return wired(h, req, lan).Code
	}
	if code := post("/config/set", 2<<20); code != http.StatusRequestEntityTooLarge {
		t.Errorf("2 MB to /config/set: status %d, want 413", code)
	}
	if code := post("/config/set", 1000); code != http.StatusOK {
		t.Errorf("1 KB to /config/set: status %d, want 200", code)
	}
	for _, p := range []string{"/files/upload", "/modules/x/assets/upload", "/modules/x/assets/upload/a.bin", "/modules/install-custom"} {
		if code := post(p, 5<<20); code != http.StatusOK {
			t.Errorf("5 MB to %s: status %d, want 200", p, code)
		}
	}
	if got := requestBodyLimit(httptest.NewRequest("POST", "/files/upload", nil)); got < 1<<30 {
		t.Errorf("/files/upload limit %d, want at least 1 GB (sound fonts)", got)
	}
}
