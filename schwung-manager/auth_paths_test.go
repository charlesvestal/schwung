package main

import (
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"sync/atomic"
	"testing"
)

// Encoded and doubled dots or slashes after an exempt prefix (/static/,
// /login/) never reach a protected route without sign-in.
func TestWiringPathTricksDoNotBypassSignIn(t *testing.T) {
	app, _ := newLoginTestApp(t)
	mux := http.NewServeMux()
	var hit atomic.Int32
	prot := func(w http.ResponseWriter, r *http.Request) { hit.Add(1) }
	mux.HandleFunc("POST /files/upload", prot)
	mux.HandleFunc("GET /api/services", prot)
	mux.HandleFunc("POST /api/services/{id}/{action}", prot)
	mux.HandleFunc("GET /files/download", prot)
	mux.Handle("GET /static/", http.StripPrefix("/static/", http.FileServer(http.Dir(t.TempDir()))))
	mux.HandleFunc("GET /login", app.handleLogin)
	mux.HandleFunc("POST /login/challenge", app.handleLoginChallenge)
	mux.HandleFunc("POST /login/code", app.handleLoginCode)
	h := buildHandler(app, mux, []string{"/data/UserData"})
	for _, p := range []string{
		"/static/../api/services", "/static/%2e%2e/api/services", "/static/..%2fapi/services",
		"/login/../api/services", "/login/..%2fapi/services", "/static//../api/services",
		"/login/%2e%2e/api/services", "//api/services", "/static/../files/download?path=/data/UserData/x",
		"/login/../api/services/x/enable", "/static/..%2f..%2fapi/services/x/enable",
	} {
		for _, m := range []string{"GET", "POST"} {
			req := httptest.NewRequest(m, "http://move.local:7700"+p, nil)
			req.AddCookie(&http.Cookie{Name: "csrf_token", Value: "c"})
			req.Header.Set("X-CSRF-Token", "c")
			wired(h, req, lan)
		}
	}
	if n := hit.Load(); n != 0 {
		t.Errorf("a protected route was reached %d times without sign-in", n)
	}
}

// Whatever next is, the redirect a browser follows stays on this manager.
func TestSafeNextFuzz(t *testing.T) {
	alpha := []string{"/", "\\", ".", "%2f", "%5c", "%2e", "\t", "\n", "?", "#", "evil.com", "@", ":", "%09", " ", "%00"}
	base, _ := url.Parse("http://move.local:7700/login")
	bad := 0
	var gen func(prefix string, depth int)
	gen = func(prefix string, depth int) {
		if depth == 0 || bad >= 10 {
			return
		}
		for _, a := range alpha {
			s := prefix + a
			rec := httptest.NewRecorder()
			http.Redirect(rec, httptest.NewRequest("GET", "/login", nil), safeNext(s), http.StatusSeeOther)
			loc := strings.NewReplacer("\t", "", "\n", "", "\r", "").Replace(rec.Header().Get("Location"))
			if u, err := base.Parse(strings.ReplaceAll(loc, "\\", "/")); err == nil && u.Host != "move.local:7700" {
				bad++
				t.Errorf("next %q -> Location %q -> host %q", s, loc, u.Host)
			}
			gen(s, depth-1)
		}
	}
	gen("/", 4)
}
