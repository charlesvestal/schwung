package main

import (
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"net/url"
	"path/filepath"
	"strings"
	"testing"
)

func newLoginTestApp(t *testing.T) (*App, *fakeMove) {
	t.Helper()
	f, s := newFakeMove(t)
	tmpl, err := loadTemplates()
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	return &App{
		tmpl:        tmpl,
		channelPref: NewChannelPref(dir),
		basePath:    dir,
		logger:      slog.New(slog.NewTextHandler(io.Discard, nil)),
		auth:        NewAuthGate(NewMoveAuthClient(s.URL), filepath.Join(dir, "manager_auth_off")),
	}, f
}

func postForm(path string, v url.Values) *http.Request {
	req := httptest.NewRequest("POST", path, strings.NewReader(v.Encode()))
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	return req
}

func TestSafeNext(t *testing.T) {
	for in, want := range map[string]string{
		"":               "/modules",
		"https://x.com":  "/modules",
		"//x.com":        "/modules",
		`/\x.com`:        "/modules",
		"javascript:x":   "/modules",
		"/login?next=/":  "/modules",
		"/files?path=/a": "/files?path=/a",
		// http.Redirect cleans the path after this check, so the check has
		// to look at what the browser will finally get.
		"/x/../\\evil.example":  "/modules",
		"/x/..//evil.example":   "/evil.example",
		"/%5Cevil.example":      "/modules",
		"/\\/evil.example":      "/modules",
		"/a\\b":                 "/modules",
		"/x/../login":           "/modules",
		"/x/..//login/code":     "/modules",
		"/files/../modules?a=1": "/modules?a=1",
	} {
		if got := safeNext(in); got != want {
			t.Errorf("safeNext(%q) = %q, want %q", in, got, want)
		}
	}
}

func TestLoginReloadsOnceForLinksFromOtherSites(t *testing.T) {
	app, _ := newLoginTestApp(t)
	rec := httptest.NewRecorder()
	app.handleLogin(rec, httptest.NewRequest("GET", "/login?next=%2Ffiles", nil))
	body := rec.Body.String()
	if !strings.Contains(body, `http-equiv="refresh"`) ||
		!strings.Contains(body, "/login?next=%2Ffiles&amp;r=1") {
		t.Errorf("no one-time reload in:\n%s", body)
	}

	rec = httptest.NewRecorder()
	app.handleLogin(rec, httptest.NewRequest("GET", "/login?next=%2Ffiles&r=1", nil))
	body = rec.Body.String()
	if strings.Contains(body, `http-equiv="refresh"`) {
		t.Error("reloaded a second time")
	}
	if !strings.Contains(body, "Show code on Move") {
		t.Errorf("no code button in:\n%s", body)
	}
}

func TestLoginSignedInGoesStraightOn(t *testing.T) {
	app, _ := newLoginTestApp(t)
	req := httptest.NewRequest("GET", "/login?next=%2Ffiles", nil)
	req.AddCookie(&http.Cookie{Name: moveTokenCookie, Value: "good-token"})
	rec := httptest.NewRecorder()
	app.handleLogin(rec, req)
	if rec.Code != http.StatusSeeOther || rec.Header().Get("Location") != "/files" {
		t.Errorf("status %d, Location %q", rec.Code, rec.Header().Get("Location"))
	}
}

func TestLoginChallenge(t *testing.T) {
	app, f := newLoginTestApp(t)
	rec := httptest.NewRecorder()
	app.handleLoginChallenge(rec, postForm("/login/challenge", url.Values{"next": {"/files"}}))
	if f.challenges.Load() != 1 {
		t.Errorf("Move asked for %d codes, want 1", f.challenges.Load())
	}
	if !strings.Contains(rec.Body.String(), `name="code"`) {
		t.Errorf("no code field in:\n%s", rec.Body.String())
	}
	if !strings.Contains(rec.Body.String(), "moved aside") {
		t.Errorf("code page does not say Schwung's screen was moved aside:\n%s", rec.Body.String())
	}
}

// Schwung's screen must step aside BEFORE Move draws the code, or the code
// appears behind it.
func TestLoginChallengeShowsMoveScreenFirst(t *testing.T) {
	app, f := newLoginTestApp(t)
	calls := 0
	app.auth.ShowMoveScreen = func() {
		calls++
		if n := f.challenges.Load(); n != 0 {
			t.Errorf("Move already had %d challenge(s) when the screen was handed over", n)
		}
	}
	rec := httptest.NewRecorder()
	app.handleLoginChallenge(rec, postForm("/login/challenge", url.Values{}))
	if calls != 1 {
		t.Errorf("ShowMoveScreen called %d times, want 1", calls)
	}
	if f.challenges.Load() != 1 {
		t.Errorf("Move asked for %d codes, want 1", f.challenges.Load())
	}
}

func TestLoginChallengeMoveDown(t *testing.T) {
	app, _ := newLoginTestApp(t)
	app.auth.Client.BaseURL = "http://127.0.0.1:1" // nothing listens there
	rec := httptest.NewRecorder()
	app.handleLoginChallenge(rec, postForm("/login/challenge", url.Values{}))
	if !strings.Contains(rec.Body.String(), "manager_auth_off") {
		t.Errorf("unavailable page does not name the escape hatch:\n%s", rec.Body.String())
	}
}

func TestLoginWrongCode(t *testing.T) {
	app, _ := newLoginTestApp(t)
	rec := httptest.NewRecorder()
	app.handleLoginCode(rec, postForm("/login/code", url.Values{"code": {"000000"}}))
	body := rec.Body.String()
	if !strings.Contains(body, "That code didn&#39;t match") || !strings.Contains(body, "2 attempts left") {
		t.Errorf("wrong code page:\n%s", body)
	}
	if rec.Header().Get("Set-Cookie") != "" {
		t.Error("cookie set for a wrong code")
	}
}

func TestLoginMalformedCodeDoesNotReachMove(t *testing.T) {
	app, _ := newLoginTestApp(t)
	app.auth.Client.BaseURL = "http://127.0.0.1:1" // a call to Move would fail loudly
	rec := httptest.NewRecorder()
	app.handleLoginCode(rec, postForm("/login/code", url.Values{"code": {"12ab"}}))
	if !strings.Contains(rec.Body.String(), "Enter the 6 digits") {
		t.Errorf("malformed code page:\n%s", rec.Body.String())
	}
}

func TestLoginRightCodeSetsMovesCookie(t *testing.T) {
	app, _ := newLoginTestApp(t)
	rec := httptest.NewRecorder()
	app.handleLoginCode(rec, postForm("/login/code", url.Values{"code": {"123456"}, "next": {"/files"}}))
	if rec.Code != http.StatusSeeOther || rec.Header().Get("Location") != "/files" {
		t.Fatalf("status %d, Location %q", rec.Code, rec.Header().Get("Location"))
	}
	sc := rec.Header().Get("Set-Cookie")
	for _, want := range []string{moveTokenCookie + "=good-token", "Path=/", "Max-Age=2592000", "HttpOnly", "SameSite=Strict"} {
		if !strings.Contains(sc, want) {
			t.Errorf("Set-Cookie %q missing %q", sc, want)
		}
	}
	if !app.auth.Cache.valid("good-token") {
		t.Error("new token not remembered")
	}
}

// Whatever next is, the Location a signed-in visitor is sent to stays on
// this manager once http.Redirect has cleaned it.
func TestLoginRedirectStaysHere(t *testing.T) {
	app, _ := newLoginTestApp(t)
	for _, next := range []string{
		"/x/../\\evil.example", "/x/..//evil.example", "/%5Cevil.example",
		"/x/../%5Cevil.example", "/./\\evil.example", "/x/../../\\\\evil.example",
		"//evil.example", "/\\evil.example", "https://evil.example",
	} {
		req := httptest.NewRequest("GET", "/login?next="+url.QueryEscape(next), nil)
		req.AddCookie(&http.Cookie{Name: moveTokenCookie, Value: "good-token"})
		rec := httptest.NewRecorder()
		app.handleLogin(rec, req)
		loc := rec.Header().Get("Location")
		if rec.Code != http.StatusSeeOther {
			t.Errorf("next=%q: status %d, want 303", next, rec.Code)
		}
		if !strings.HasPrefix(loc, "/") || strings.HasPrefix(loc, "//") ||
			strings.HasPrefix(loc, `/\`) || strings.Contains(loc, `\`) {
			t.Errorf("next=%q: Location %q leaves this manager", next, loc)
		}
	}
}
