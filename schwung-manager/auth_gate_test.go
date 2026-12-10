package main

import (
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func newTestGate(t *testing.T) (*AuthGate, *fakeMove) {
	t.Helper()
	f, s := newFakeMove(t)
	g := NewAuthGate(NewMoveAuthClient(s.URL), filepath.Join(t.TempDir(), "manager_auth_off"))
	return g, f
}

var okHandler = http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
	w.Write([]byte("ok"))
})

// serve runs one request through the gate from the given address.
func serve(g *AuthGate, req *http.Request, remote string) *httptest.ResponseRecorder {
	req.RemoteAddr = remote
	rec := httptest.NewRecorder()
	g.Middleware(okHandler).ServeHTTP(rec, req)
	return rec
}

const lan = "192.168.1.50:51000"

func TestAuthGateLocalIsExempt(t *testing.T) {
	g, _ := newTestGate(t)
	for _, addr := range []string{"127.0.0.1:5000", "[::1]:5000"} {
		rec := serve(g, httptest.NewRequest("GET", "/files", nil), addr)
		if rec.Code != 200 {
			t.Errorf("%s: status %d, want 200", addr, rec.Code)
		}
	}
}

func TestAuthGateForwardedHeaderIsNotLocal(t *testing.T) {
	g, _ := newTestGate(t)
	req := httptest.NewRequest("GET", "/files", nil)
	req.Header.Set("X-Forwarded-For", "127.0.0.1")
	if rec := serve(g, req, lan); rec.Code == 200 {
		t.Error("X-Forwarded-For made a network request look local")
	}
}

func TestAuthGateExemptPaths(t *testing.T) {
	g, _ := newTestGate(t)
	for _, p := range []string{"/login", "/login/code", "/static/style.css"} {
		if rec := serve(g, httptest.NewRequest("GET", p, nil), lan); rec.Code != 200 {
			t.Errorf("%s: status %d, want 200", p, rec.Code)
		}
	}
}

func TestAuthGateBrowserRedirect(t *testing.T) {
	g, _ := newTestGate(t)
	rec := serve(g, httptest.NewRequest("GET", "/files?path=/data/UserData", nil), lan)
	if rec.Code != http.StatusSeeOther {
		t.Fatalf("status %d, want 303", rec.Code)
	}
	want := "/login?next=%2Ffiles%3Fpath%3D%2Fdata%2FUserData"
	if loc := rec.Header().Get("Location"); loc != want {
		t.Errorf("Location %q, want %q", loc, want)
	}

	rec = serve(g, httptest.NewRequest("POST", "/files/delete", nil), lan)
	if loc := rec.Header().Get("Location"); loc != "/login?next=%2F" {
		t.Errorf("POST Location %q, want /login?next=%%2F", loc)
	}
}

func TestAuthGateAPIGets401(t *testing.T) {
	g, _ := newTestGate(t)
	for _, p := range []string{"/api/modules", "/ws/remote-ui"} {
		rec := serve(g, httptest.NewRequest("GET", p, nil), lan)
		if rec.Code != http.StatusUnauthorized {
			t.Errorf("%s: status %d, want 401", p, rec.Code)
		}
		if ct := rec.Header().Get("Content-Type"); !strings.HasPrefix(ct, "application/json") {
			t.Errorf("%s: Content-Type %q, want JSON", p, ct)
		}
	}
}

func TestAuthGateHtmxRedirect(t *testing.T) {
	g, _ := newTestGate(t)
	req := httptest.NewRequest("GET", "/modules", nil)
	req.Header.Set("HX-Request", "true")
	rec := serve(g, req, lan)
	if rec.Code != http.StatusUnauthorized || rec.Header().Get("HX-Redirect") == "" {
		t.Errorf("htmx: status %d, HX-Redirect %q", rec.Code, rec.Header().Get("HX-Redirect"))
	}
}

func TestAuthGateValidTokenAndCache(t *testing.T) {
	g, f := newTestGate(t)

	req := httptest.NewRequest("GET", "/files", nil)
	req.AddCookie(&http.Cookie{Name: moveTokenCookie, Value: "good-token"})
	if rec := serve(g, req, lan); rec.Code != 200 {
		t.Fatalf("cookie: status %d, want 200", rec.Code)
	}

	req = httptest.NewRequest("GET", "/api/modules", nil)
	req.Header.Set(moveTokenCookie, "good-token")
	if rec := serve(g, req, lan); rec.Code != 200 {
		t.Fatalf("header: status %d, want 200", rec.Code)
	}
	if n := f.checks.Load(); n != 1 {
		t.Errorf("Move asked %d times, want 1 (second answer from the cache)", n)
	}

	req = httptest.NewRequest("GET", "/files", nil)
	req.AddCookie(&http.Cookie{Name: moveTokenCookie, Value: "bad-token"})
	if rec := serve(g, req, lan); rec.Code != http.StatusSeeOther {
		t.Errorf("bad token: status %d, want 303", rec.Code)
	}
}

func TestAuthGateMoveUnavailable(t *testing.T) {
	g, f := newTestGate(t)
	f.broken.Store(true)

	req := httptest.NewRequest("GET", "/api/modules", nil)
	req.Header.Set(moveTokenCookie, "good-token")
	if rec := serve(g, req, lan); rec.Code != http.StatusServiceUnavailable {
		t.Errorf("API: status %d, want 503", rec.Code)
	}

	req = httptest.NewRequest("GET", "/files", nil)
	req.AddCookie(&http.Cookie{Name: moveTokenCookie, Value: "good-token"})
	rec := serve(g, req, lan)
	if rec.Code != http.StatusSeeOther || !strings.HasPrefix(rec.Header().Get("Location"), "/login") {
		t.Errorf("browser: status %d, Location %q", rec.Code, rec.Header().Get("Location"))
	}
}

func TestAuthGateEscapeHatch(t *testing.T) {
	g, _ := newTestGate(t)
	if err := os.WriteFile(g.OffFile, nil, 0644); err != nil {
		t.Fatal(err)
	}
	if rec := serve(g, httptest.NewRequest("GET", "http://move.local:7700/files", nil), lan); rec.Code != 200 {
		t.Errorf("escape hatch on: status %d, want 200", rec.Code)
	}
	if !g.Off() {
		t.Error("Off() = false with the file present")
	}
}

// If Move ever answers 200 for a token it never issued (a firmware that made
// the version endpoint public, or trusts loopback), every junk token would
// pass. The gate checks a random token too, and while Move accepts it, it
// treats Move as unable to check sign-in.
func TestAuthGateRefusesWhenMoveAcceptsAnyToken(t *testing.T) {
	g, f := newTestGate(t)
	clk := time.Unix(1_000_000, 0)
	g.now = func() time.Time { return clk }
	g.Cache = newTokenCache(5*time.Minute, 256, func() time.Time { return clk })
	f.acceptAny.Store(true)

	req := httptest.NewRequest("GET", "/api/modules", nil)
	req.Header.Set(moveTokenCookie, "junk")
	if rec := serve(g, req, lan); rec.Code != http.StatusServiceUnavailable {
		t.Fatalf("junk token while Move accepts anything: status %d, want 503", rec.Code)
	}
	if f.probes.Load() != 1 {
		t.Fatalf("probes = %d, want 1", f.probes.Load())
	}
	// The verdict is kept for 5 minutes: no probe per request.
	req = httptest.NewRequest("GET", "/api/modules", nil)
	req.Header.Set(moveTokenCookie, "junk2")
	serve(g, req, lan)
	if f.probes.Load() != 1 {
		t.Errorf("probed again within 5 minutes (%d probes)", f.probes.Load())
	}

	// Move is fixed; the next probe after 5 minutes lets real checks through.
	f.acceptAny.Store(false)
	clk = clk.Add(5*time.Minute + time.Second)
	req = httptest.NewRequest("GET", "/api/modules", nil)
	req.Header.Set(moveTokenCookie, "good-token")
	if rec := serve(g, req, lan); rec.Code != http.StatusOK {
		t.Errorf("good token after Move recovered: status %d, want 200", rec.Code)
	}
	req = httptest.NewRequest("GET", "/api/modules", nil)
	req.Header.Set(moveTokenCookie, "junk3")
	if rec := serve(g, req, lan); rec.Code != http.StatusUnauthorized {
		t.Errorf("junk token after Move recovered: status %d, want 401", rec.Code)
	}
}

// While sign-in is switched off, a DNS-rebinding page (attacker.example
// resolving to the Move) could drive the manager from a browser on the
// network. Only this device's own names and addresses are answered then.
func TestAuthGateOffAcceptsOnlyOwnHostNames(t *testing.T) {
	g, _ := newTestGate(t)
	g.hostname = func() (string, error) { return "mymove", nil }
	g.interfaceIPs = func() []net.IP { return []net.IP{net.ParseIP("192.168.1.20"), net.ParseIP("fe80::1")} }
	if err := os.WriteFile(g.OffFile, nil, 0644); err != nil {
		t.Fatal(err)
	}
	get := func(host, remote string) int {
		req := httptest.NewRequest("GET", "/files", nil)
		req.Host = host
		return serve(g, req, remote).Code
	}
	for host, want := range map[string]int{
		"move.local:7700":     200,
		"MOVE.LOCAL.:7700":    200,
		"mymove.local:7700":   200,
		"localhost:7700":      200,
		"192.168.1.20:7700":   200,
		"[fe80::1]:7700":      200,
		"127.0.0.1:7700":      200,
		"attacker.example":    http.StatusMisdirectedRequest,
		"10.9.9.9:7700":       http.StatusMisdirectedRequest,
		"move.local.evil.com": http.StatusMisdirectedRequest,
	} {
		if got := get(host, lan); got != want {
			t.Errorf("sign-in off, Host %q: status %d, want %d", host, got, want)
		}
	}
	// The device's own tools are not affected.
	if got := get("whatever", "127.0.0.1:5000"); got != 200 {
		t.Errorf("sign-in off, local request: status %d, want 200", got)
	}
	// With sign-in on, the name does not matter: no cookie goes to a
	// rebinding name, so the gate refuses anyway.
	os.Remove(g.OffFile)
	g.offChecked = time.Time{}
	if got := get("attacker.example", lan); got != http.StatusSeeOther {
		t.Errorf("sign-in on, Host attacker.example: status %d, want the sign-in redirect", got)
	}
}
