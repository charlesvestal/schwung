# schwung-manager login Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers-extended-cc:subagent-driven-development (recommended) or superpowers-extended-cc:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Require a Move Manager sign-in for every network request to schwung-manager, reusing Move's own code-on-screen flow and cookie.

**Architecture:** A small client talks to Move Manager's API on `127.0.0.1:80`. A middleware lets a request through if it comes from the device itself, if the escape-hatch file exists, or if its `Ableton-Challenge-Response-Token` (cookie or header) is valid according to Move (answers remembered for 5 minutes). A standalone login page runs Move's challenge flow and sets the same cookie Move sets.

**Tech Stack:** Go 1.26 (`schwung-manager/`, package `main`, `net/http`, `html/template`), `httptest` for tests, BusyBox shell for `install.sh`.

**Spec:** `docs/plans/2026-12-10-manager-login-design.md`

**User decisions (already made):**
- "we could also use the similar method (or even the same method and cookie) as move.local does" → reuse Move Manager's sign-in, no password of our own.
- Recovery is SSH only: the `manager_auth_off` file ("B, is good").
- Requests from the device itself are exempt (agreed with the design).
- Module services come after this, as a separate design.

**Working directory:** the worktree `/Volumes/ExtFS/charlesvestal/github/schwung-parent/schwung-manager-login` on branch `feat/manager-login`. Go commands run in `schwung-manager/`. `main` is protected: finish with a PR, never push to `main`.

**Commit messages:** plain, no trailers.

---

## File structure

| File | Responsibility |
|---|---|
| `schwung-manager/move_auth.go` (new) | Client for Move Manager's sign-in API: check a token, request a code, submit a code |
| `schwung-manager/auth_cache.go` (new) | Remembers valid tokens for 5 minutes, keyed by SHA-256, capped in size |
| `schwung-manager/auth_gate.go` (new) | The middleware: exemptions, escape hatch, token check, what to send back when not signed in |
| `schwung-manager/auth_login.go` (new) | `/login` handlers and `safeNext` |
| `schwung-manager/templates/login.html` (new) | Standalone login page (no site nav) |
| `schwung-manager/main.go` (modify) | `App.auth` field, `-move-api` flag, routes, middleware order, standalone template loading, banner flag in `render` |
| `schwung-manager/templates/base.html` (modify) | Banner while the escape hatch is on |
| `schwung-manager/middleware/security.go` (modify) | CSRF skips requests from the device itself |
| `scripts/install.sh` (modify) | "Rebooting Move..." call made on the device over SSH |
| Tests: `move_auth_test.go`, `auth_cache_test.go`, `auth_gate_test.go`, `auth_login_test.go`, `middleware/security_test.go` (new or extended) | |
| `CLAUDE.md`, `docs/plans/2026-12-10-manager-login-design.md` (modify) | Docs |

---

### Task 1: Move sign-in API client

**Goal:** A tested Go client that checks a token, asks Move to show a code, and submits a code, against Move Manager's API.

**Files:**
- Create: `schwung-manager/move_auth.go`
- Test: `schwung-manager/move_auth_test.go`

**Acceptance Criteria:**
- [ ] `Check` returns `moveAuthValid` for 200, `moveAuthInvalid` for 401, `moveAuthUnavailable` for any other status or a connection error
- [ ] `RequestCode` returns nil on 200 and an error otherwise
- [ ] `SubmitCode` returns the token and Move's cookie on 200; `Wrong: true` with `RetriesLeft` on 400/401/403; an error otherwise
- [ ] The fake Move server used here is reusable by later tests

**Verify:** `cd schwung-manager && go test -run 'TestMoveAuth' -v .` → all PASS

**Steps:**

- [ ] **Step 1: Write the failing tests and the shared fake Move**

`schwung-manager/move_auth_test.go`:

```go
package main

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"sync/atomic"
	"testing"
)

// fakeMove stands in for Move Manager's sign-in API on port 80.
// The valid token is "good-token"; the valid code is "123456".
type fakeMove struct {
	checks     atomic.Int32
	challenges atomic.Int32
	broken     atomic.Bool // every check answers 500
}

func newFakeMove(t *testing.T) (*fakeMove, *httptest.Server) {
	t.Helper()
	f := &fakeMove{}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /api/v1/system/version", func(w http.ResponseWriter, r *http.Request) {
		f.checks.Add(1)
		if f.broken.Load() {
			w.WriteHeader(http.StatusInternalServerError)
			return
		}
		tok := r.Header.Get(moveTokenCookie)
		if c, err := r.Cookie(moveTokenCookie); tok == "" && err == nil {
			tok = c.Value
		}
		if tok == "good-token" {
			w.Write([]byte(`{"version":"2.2.0b1"}`))
			return
		}
		w.WriteHeader(http.StatusUnauthorized)
	})
	mux.HandleFunc("POST /api/v1/challenge", func(w http.ResponseWriter, r *http.Request) {
		f.challenges.Add(1)
		w.WriteHeader(http.StatusOK)
	})
	mux.HandleFunc("POST /api/v1/challenge-response", func(w http.ResponseWriter, r *http.Request) {
		var body struct {
			Secret string `json:"secret"`
		}
		json.NewDecoder(r.Body).Decode(&body)
		if body.Secret == "123456" {
			http.SetCookie(w, &http.Cookie{
				Name: moveTokenCookie, Value: "good-token", Path: "/",
				HttpOnly: true, SameSite: http.SameSiteStrictMode, MaxAge: 2592000,
			})
			w.Header().Set("Content-Type", "application/json")
			w.Write([]byte(`{"token":"good-token"}`))
			return
		}
		w.Header().Set("X-Retries-Left", "2")
		w.WriteHeader(http.StatusForbidden)
	})
	s := httptest.NewServer(mux)
	t.Cleanup(s.Close)
	return f, s
}

func TestMoveAuthCheck(t *testing.T) {
	f, s := newFakeMove(t)
	c := NewMoveAuthClient(s.URL)
	ctx := context.Background()
	if got := c.Check(ctx, "good-token"); got != moveAuthValid {
		t.Errorf("good token: got %v, want valid", got)
	}
	if got := c.Check(ctx, "bad-token"); got != moveAuthInvalid {
		t.Errorf("bad token: got %v, want invalid", got)
	}
	f.broken.Store(true)
	if got := c.Check(ctx, "good-token"); got != moveAuthUnavailable {
		t.Errorf("500 from Move: got %v, want unavailable", got)
	}
}

func TestMoveAuthCheckUnreachable(t *testing.T) {
	_, s := newFakeMove(t)
	c := NewMoveAuthClient(s.URL)
	s.Close()
	if got := c.Check(context.Background(), "good-token"); got != moveAuthUnavailable {
		t.Errorf("unreachable Move: got %v, want unavailable", got)
	}
}

func TestMoveAuthRequestCode(t *testing.T) {
	f, s := newFakeMove(t)
	c := NewMoveAuthClient(s.URL)
	if err := c.RequestCode(context.Background()); err != nil {
		t.Fatalf("RequestCode: %v", err)
	}
	if f.challenges.Load() != 1 {
		t.Errorf("challenges = %d, want 1", f.challenges.Load())
	}
}

func TestMoveAuthSubmitCode(t *testing.T) {
	_, s := newFakeMove(t)
	c := NewMoveAuthClient(s.URL)
	ctx := context.Background()

	res, err := c.SubmitCode(ctx, "123456")
	if err != nil {
		t.Fatalf("right code: %v", err)
	}
	if res.Wrong || res.Token != "good-token" {
		t.Errorf("right code: got %+v", res)
	}
	if res.Cookie == nil || res.Cookie.MaxAge != 2592000 {
		t.Errorf("right code: Move's cookie not captured: %+v", res.Cookie)
	}

	res, err = c.SubmitCode(ctx, "000000")
	if err != nil {
		t.Fatalf("wrong code: %v", err)
	}
	if !res.Wrong || res.RetriesLeft != 2 {
		t.Errorf("wrong code: got %+v, want Wrong with 2 retries", res)
	}
}
```

- [ ] **Step 2: Run the tests to see them fail**

Run: `cd schwung-manager && go test -run 'TestMoveAuth' -v .`
Expected: build failure, `undefined: moveTokenCookie` / `NewMoveAuthClient`.

- [ ] **Step 3: Write the client**

`schwung-manager/move_auth.go`:

```go
// schwung-manager/move_auth.go
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"strconv"
	"strings"
	"time"
)

// moveTokenCookie is Move Manager's sign-in cookie, and the header name its
// API also accepts. Measured on Move 2.2.0b1: Max-Age 30 days, HttpOnly,
// SameSite=Strict, no Domain.
const moveTokenCookie = "Ableton-Challenge-Response-Token"

type moveAuthStatus int

const (
	moveAuthValid moveAuthStatus = iota
	moveAuthInvalid
	moveAuthUnavailable // Move did not answer 200 or 401
)

// MoveAuthClient talks to Move Manager's sign-in API on this device.
type MoveAuthClient struct {
	BaseURL string // "http://127.0.0.1" on the device
	HTTP    *http.Client
}

func NewMoveAuthClient(baseURL string) *MoveAuthClient {
	return &MoveAuthClient{
		BaseURL: strings.TrimRight(baseURL, "/"),
		HTTP:    &http.Client{Timeout: 3 * time.Second},
	}
}

// Check asks Move whether token is signed in, with the cheapest read-only
// call that needs a token.
func (c *MoveAuthClient) Check(ctx context.Context, token string) moveAuthStatus {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, c.BaseURL+"/api/v1/system/version", nil)
	if err != nil {
		return moveAuthUnavailable
	}
	req.Header.Set(moveTokenCookie, token)
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return moveAuthUnavailable
	}
	defer resp.Body.Close()
	io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
	switch resp.StatusCode {
	case http.StatusOK:
		return moveAuthValid
	case http.StatusUnauthorized:
		return moveAuthInvalid
	}
	return moveAuthUnavailable
}

// RequestCode asks Move to show a sign-in code on its screen.
func (c *MoveAuthClient) RequestCode(ctx context.Context) error {
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, c.BaseURL+"/api/v1/challenge", nil)
	if err != nil {
		return err
	}
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("move challenge: status %d", resp.StatusCode)
	}
	return nil
}

// codeResult is what Move said about a submitted code.
type codeResult struct {
	Token       string
	Cookie      *http.Cookie // Move's own Set-Cookie for the token, if it sent one
	Wrong       bool         // Move refused the code
	RetriesLeft int          // from X-Retries-Left; -1 when Move did not say
}

// SubmitCode sends the code the user typed. A wrong code is not an error;
// an answer we do not recognise is.
func (c *MoveAuthClient) SubmitCode(ctx context.Context, code string) (codeResult, error) {
	res := codeResult{RetriesLeft: -1}
	body, _ := json.Marshal(map[string]string{"secret": code})
	req, err := http.NewRequestWithContext(ctx, http.MethodPost,
		c.BaseURL+"/api/v1/challenge-response", bytes.NewReader(body))
	if err != nil {
		return res, err
	}
	req.Header.Set("Content-Type", "application/json")
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return res, err
	}
	defer resp.Body.Close()
	if n, err := strconv.Atoi(resp.Header.Get("X-Retries-Left")); err == nil {
		res.RetriesLeft = n
	}
	switch resp.StatusCode {
	case http.StatusOK:
		var out struct {
			Token string `json:"token"`
		}
		if err := json.NewDecoder(io.LimitReader(resp.Body, 4096)).Decode(&out); err != nil || out.Token == "" {
			return res, fmt.Errorf("move challenge-response: no token in answer")
		}
		res.Token = out.Token
		for _, ck := range resp.Cookies() {
			if ck.Name == moveTokenCookie {
				res.Cookie = ck
			}
		}
		return res, nil
	case http.StatusBadRequest, http.StatusUnauthorized, http.StatusForbidden:
		res.Wrong = true
		return res, nil
	}
	return res, fmt.Errorf("move challenge-response: status %d", resp.StatusCode)
}
```

- [ ] **Step 4: Run the tests to see them pass**

Run: `cd schwung-manager && go test -run 'TestMoveAuth' -v .`
Expected: 4 tests PASS.

- [ ] **Step 5: Commit**

```bash
git add schwung-manager/move_auth.go schwung-manager/move_auth_test.go
git commit -m "manager: client for Move Manager's sign-in API"
```

---

### Task 2: Token cache

**Goal:** Remember tokens Move confirmed for 5 minutes, without storing them in the clear and without unbounded growth.

**Files:**
- Create: `schwung-manager/auth_cache.go`
- Test: `schwung-manager/auth_cache_test.go`

**Acceptance Criteria:**
- [ ] A remembered token is valid until its time runs out, then invalid
- [ ] `forget` removes a token at once
- [ ] The map never holds more than `max` entries
- [ ] Keys are SHA-256 of the token, never the token itself

**Verify:** `cd schwung-manager && go test -run 'TestTokenCache' -v .` → all PASS

**Steps:**

- [ ] **Step 1: Write the failing tests**

`schwung-manager/auth_cache_test.go`:

```go
package main

import (
	"fmt"
	"testing"
	"time"
)

type fakeClock struct{ t time.Time }

func (c *fakeClock) now() time.Time          { return c.t }
func (c *fakeClock) advance(d time.Duration) { c.t = c.t.Add(d) }

func TestTokenCacheExpires(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1_000_000, 0)}
	c := newTokenCache(5*time.Minute, 10, clk.now)
	c.remember("tok")
	if !c.valid("tok") {
		t.Fatal("just remembered: want valid")
	}
	clk.advance(4*time.Minute + 59*time.Second)
	if !c.valid("tok") {
		t.Error("before 5 minutes: want valid")
	}
	clk.advance(2 * time.Second)
	if c.valid("tok") {
		t.Error("after 5 minutes: want invalid")
	}
}

func TestTokenCacheForget(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1_000_000, 0)}
	c := newTokenCache(5*time.Minute, 10, clk.now)
	c.remember("tok")
	c.forget("tok")
	if c.valid("tok") {
		t.Error("forgotten token still valid")
	}
}

func TestTokenCacheCap(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1_000_000, 0)}
	c := newTokenCache(5*time.Minute, 10, clk.now)
	for i := 0; i < 100; i++ {
		c.remember(fmt.Sprintf("tok-%d", i))
		if n := c.size(); n > 10 {
			t.Fatalf("size %d after %d inserts, cap is 10", n, i+1)
		}
	}
	if !c.valid("tok-99") {
		t.Error("the newest token must survive the cap")
	}
}

func TestTokenCacheDoesNotStoreTokens(t *testing.T) {
	c := newTokenCache(5*time.Minute, 10, time.Now)
	c.remember("secret-token-value")
	for k := range c.m {
		if string(k[:]) == "secret-token-value" {
			t.Fatal("token stored in the clear")
		}
	}
}
```

- [ ] **Step 2: Run the tests to see them fail**

Run: `cd schwung-manager && go test -run 'TestTokenCache' -v .`
Expected: build failure, `undefined: newTokenCache`.

- [ ] **Step 3: Write the cache**

`schwung-manager/auth_cache.go`:

```go
// schwung-manager/auth_cache.go
package main

import (
	"crypto/sha256"
	"sync"
	"time"
)

// tokenCache remembers tokens Move confirmed, so not every request costs a
// call to Move. Keys are SHA-256 of the token. When full, expired entries
// are dropped first; if it is still full, it is cleared, which only costs
// some extra checks with Move.
type tokenCache struct {
	mu  sync.Mutex
	ttl time.Duration
	max int
	now func() time.Time
	m   map[[32]byte]time.Time // token hash -> expiry
}

func newTokenCache(ttl time.Duration, max int, now func() time.Time) *tokenCache {
	return &tokenCache{ttl: ttl, max: max, now: now, m: make(map[[32]byte]time.Time)}
}

func (c *tokenCache) valid(token string) bool {
	key := sha256.Sum256([]byte(token))
	c.mu.Lock()
	defer c.mu.Unlock()
	exp, ok := c.m[key]
	if !ok {
		return false
	}
	if c.now().Before(exp) {
		return true
	}
	delete(c.m, key)
	return false
}

func (c *tokenCache) remember(token string) {
	key := sha256.Sum256([]byte(token))
	c.mu.Lock()
	defer c.mu.Unlock()
	if _, ok := c.m[key]; !ok && len(c.m) >= c.max {
		now := c.now()
		for k, exp := range c.m {
			if !now.Before(exp) {
				delete(c.m, k)
			}
		}
		if len(c.m) >= c.max {
			c.m = make(map[[32]byte]time.Time)
		}
	}
	c.m[key] = c.now().Add(c.ttl)
}

func (c *tokenCache) forget(token string) {
	key := sha256.Sum256([]byte(token))
	c.mu.Lock()
	defer c.mu.Unlock()
	delete(c.m, key)
}

func (c *tokenCache) size() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.m)
}
```

- [ ] **Step 4: Run the tests to see them pass**

Run: `cd schwung-manager && go test -run 'TestTokenCache' -v .`
Expected: 4 tests PASS.

- [ ] **Step 5: Commit**

```bash
git add schwung-manager/auth_cache.go schwung-manager/auth_cache_test.go
git commit -m "manager: remember tokens Move confirmed for 5 minutes"
```

---

### Task 3: The sign-in middleware

**Goal:** A middleware that lets through requests from the device, requests while the escape hatch is on, and requests with a valid token, and answers everything else in the right form (redirect, 401 JSON, htmx redirect, 503).

**Files:**
- Create: `schwung-manager/auth_gate.go`
- Test: `schwung-manager/auth_gate_test.go`

**Acceptance Criteria:**
- [ ] `RemoteAddr` 127.0.0.1 or ::1 passes with no token; `X-Forwarded-For: 127.0.0.1` from a network address does not
- [ ] `/login`, `/login/...` and `/static/...` pass with no token
- [ ] A valid cookie or header passes; a second request within 5 minutes does not call Move again
- [ ] No or invalid token: a browser GET is redirected (303) to `/login?next=<escaped request URI>`; a POST to `/login?next=%2F`; `/api/` and `/ws/` paths get 401 JSON; an htmx request gets 401 with `HX-Redirect`
- [ ] Move unavailable: API requests get 503 JSON; browser requests are redirected to `/login`
- [ ] With the escape-hatch file present, everything passes

**Verify:** `cd schwung-manager && go test -run 'TestAuthGate' -v .` → all PASS

**Steps:**

- [ ] **Step 1: Write the failing tests**

`schwung-manager/auth_gate_test.go`:

```go
package main

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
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
	if rec := serve(g, httptest.NewRequest("GET", "/files", nil), lan); rec.Code != 200 {
		t.Errorf("escape hatch on: status %d, want 200", rec.Code)
	}
	if !g.Off() {
		t.Error("Off() = false with the file present")
	}
}
```

- [ ] **Step 2: Run the tests to see them fail**

Run: `cd schwung-manager && go test -run 'TestAuthGate' -v .`
Expected: build failure, `undefined: AuthGate` / `NewAuthGate`.

- [ ] **Step 3: Write the middleware**

`schwung-manager/auth_gate.go`:

```go
// schwung-manager/auth_gate.go
package main

import (
	"context"
	"net"
	"net/http"
	"net/url"
	"os"
	"strings"
	"sync"
	"time"
)

// AuthGate requires a Move Manager sign-in for requests from the network.
// See docs/plans/2026-12-10-manager-login-design.md.
type AuthGate struct {
	Client  *MoveAuthClient
	Cache   *tokenCache
	OffFile string // escape hatch: while this file exists, nothing is checked

	now        func() time.Time
	offMu      sync.Mutex
	offChecked time.Time
	offVal     bool
}

func NewAuthGate(client *MoveAuthClient, offFile string) *AuthGate {
	return &AuthGate{
		Client:  client,
		Cache:   newTokenCache(5*time.Minute, 256, time.Now),
		OffFile: offFile,
		now:     time.Now,
	}
}

// Off reports whether the escape-hatch file exists. The answer is kept for
// 3 seconds so a busy page does not stat the file on every request.
func (g *AuthGate) Off() bool {
	g.offMu.Lock()
	defer g.offMu.Unlock()
	now := g.now()
	if !g.offChecked.IsZero() && now.Sub(g.offChecked) < 3*time.Second {
		return g.offVal
	}
	_, err := os.Stat(g.OffFile)
	g.offVal = err == nil
	g.offChecked = now
	return g.offVal
}

// Allowed checks a token: the cache first, then Move.
func (g *AuthGate) Allowed(ctx context.Context, token string) moveAuthStatus {
	if token == "" {
		return moveAuthInvalid
	}
	if g.Cache.valid(token) {
		return moveAuthValid
	}
	st := g.Client.Check(ctx, token)
	switch st {
	case moveAuthValid:
		g.Cache.remember(token)
	case moveAuthInvalid:
		g.Cache.forget(token)
	}
	return st
}

// isLocalRequest is true for a connection from the device itself. Only the
// socket address counts: the manager is not behind a proxy, so a forwarded
// header is just something a client typed.
func isLocalRequest(r *http.Request) bool {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		return false
	}
	ip := net.ParseIP(host)
	return ip != nil && ip.IsLoopback()
}

// requestToken takes the token from the header (scripts) or the cookie
// (browsers).
func requestToken(r *http.Request) string {
	if t := r.Header.Get(moveTokenCookie); t != "" {
		return t
	}
	if c, err := r.Cookie(moveTokenCookie); err == nil {
		return c.Value
	}
	return ""
}

func authExemptPath(p string) bool {
	return p == "/login" || strings.HasPrefix(p, "/login/") || strings.HasPrefix(p, "/static/")
}

func wantsJSON(r *http.Request) bool {
	p := r.URL.Path
	return strings.HasPrefix(p, "/api/") || strings.HasPrefix(p, "/ws/") ||
		r.Header.Get(moveTokenCookie) != "" ||
		strings.Contains(r.Header.Get("Accept"), "application/json")
}

// loginURL is where a browser goes to sign in. A GET comes back to the same
// address afterwards; anything else comes back to the start page, because a
// POST cannot be replayed.
func loginURL(r *http.Request) string {
	next := "/"
	if r.Method == http.MethodGet {
		next = r.URL.RequestURI()
	}
	return "/login?next=" + url.QueryEscape(next)
}

func (g *AuthGate) Middleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if isLocalRequest(r) || authExemptPath(r.URL.Path) || g.Off() {
			next.ServeHTTP(w, r)
			return
		}
		switch g.Allowed(r.Context(), requestToken(r)) {
		case moveAuthValid:
			next.ServeHTTP(w, r)
		case moveAuthUnavailable:
			if wantsJSON(r) {
				writeAuthJSON(w, http.StatusServiceUnavailable,
					`{"error":"cannot check sign-in: Move Manager is not answering"}`)
				return
			}
			http.Redirect(w, r, loginURL(r), http.StatusSeeOther)
		default:
			if r.Header.Get("HX-Request") != "" {
				w.Header().Set("HX-Redirect", loginURL(r))
				w.WriteHeader(http.StatusUnauthorized)
				return
			}
			if wantsJSON(r) {
				writeAuthJSON(w, http.StatusUnauthorized,
					`{"error":"sign in required","login":"/login"}`)
				return
			}
			http.Redirect(w, r, loginURL(r), http.StatusSeeOther)
		}
	})
}

func writeAuthJSON(w http.ResponseWriter, status int, body string) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	w.Write([]byte(body))
}
```

- [ ] **Step 4: Run the tests to see them pass**

Run: `cd schwung-manager && go test -run 'TestAuthGate' -v .`
Expected: 9 tests PASS.

- [ ] **Step 5: Commit**

```bash
git add schwung-manager/auth_gate.go schwung-manager/auth_gate_test.go
git commit -m "manager: require a Move Manager sign-in for network requests"
```

---

### Task 4: The login page

**Goal:** `/login` runs Move's code flow and sets Move's cookie, with the one-time reload for links from other sites and safe `next` handling.

**Files:**
- Create: `schwung-manager/auth_login.go`
- Create: `schwung-manager/templates/login.html`
- Modify: `schwung-manager/main.go` (`App` struct gains `auth *AuthGate`; `loadTemplates` loads standalone pages)
- Test: `schwung-manager/auth_login_test.go`

**Acceptance Criteria:**
- [ ] `GET /login` with no token and no `r=1` returns a page with `<meta http-equiv="refresh">` to `/login?next=...&r=1`
- [ ] `GET /login?r=1` with no token shows the "Show code on Move" button
- [ ] `GET /login` with a valid token redirects (303) to `next`
- [ ] `POST /login/challenge` calls Move once and shows the code form; when Move fails it shows the "can't check sign-in" text naming `manager_auth_off`
- [ ] `POST /login/code` with a wrong code shows "That code didn't match" and "2 attempts left"; with a non-6-digit value it does not call Move
- [ ] `POST /login/code` with the right code sets `Ableton-Challenge-Response-Token` with `Path=/`, `HttpOnly`, `SameSite=Strict`, `Max-Age=2592000`, and redirects to `next`
- [ ] `safeNext` turns `""`, `https://x`, `//x`, `/\x`, `javascript:x` and `/login...` into `/modules`, and keeps `/files?path=/a`

**Verify:** `cd schwung-manager && go test -run 'TestLogin|TestSafeNext' -v .` → all PASS

**Steps:**

- [ ] **Step 1: Write the failing tests**

`schwung-manager/auth_login_test.go`:

```go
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
		"":              "/modules",
		"https://x.com": "/modules",
		"//x.com":       "/modules",
		`/\x.com`:       "/modules",
		"javascript:x":  "/modules",
		"/login?next=/": "/modules",
		"/files?path=/a": "/files?path=/a",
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
	if !strings.Contains(body, "That code didn't match") || !strings.Contains(body, "2 attempts left") {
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
```

- [ ] **Step 2: Run the tests to see them fail**

Run: `cd schwung-manager && go test -run 'TestLogin|TestSafeNext' -v .`
Expected: build failure, `undefined: safeNext` and `app.auth` unknown field.

- [ ] **Step 3: Add `auth` to `App` and load standalone pages**

In `schwung-manager/main.go`, add the field to `type App struct` (after `downloadMu sync.Mutex`):

```go
	auth          *AuthGate       // Move Manager sign-in; nil only in tests that do not need it
```

In `loadTemplates()`, before `return m, nil`:

```go
	// Standalone pages have their own full HTML and no site navigation, so
	// they are not cloned from the base layout. The login page is one: a
	// visitor who is not signed in must not see links into the manager.
	for _, page := range []string{"templates/login.html"} {
		t, err := template.New("").Funcs(funcMap).ParseFS(templatesFS, page)
		if err != nil {
			return nil, fmt.Errorf("parsing %s: %w", page, err)
		}
		m[filepath.Base(page)] = t
	}
```

- [ ] **Step 4: Write the handlers**

`schwung-manager/auth_login.go`:

```go
// schwung-manager/auth_login.go
package main

import (
	"fmt"
	"net/http"
	"net/url"
	"strings"
)

const loginDefaultNext = "/modules"

// safeNext keeps a post-login destination on this manager, so the login
// page cannot be used to send someone elsewhere.
func safeNext(s string) string {
	if s == "" || !strings.HasPrefix(s, "/") || strings.HasPrefix(s, "//") ||
		strings.HasPrefix(s, `/\`) || strings.HasPrefix(s, "/login") {
		return loginDefaultNext
	}
	u, err := url.Parse(s)
	if err != nil || u.Scheme != "" || u.Host != "" {
		return loginDefaultNext
	}
	return s
}

func (app *App) renderLogin(w http.ResponseWriter, r *http.Request, mode, next, message string) {
	app.render(w, r, "login.html", map[string]any{
		"Mode":    mode, // reload | start | code | unavailable
		"Next":    next,
		"Message": message,
		"OffFile": app.auth.OffFile,
	})
}

// handleLogin is GET /login.
//
// Move's cookie is SameSite=Strict, so a visit that starts from a link on
// another site arrives without it even when the browser holds one. A page
// with no token therefore reloads itself once from this address; that
// request is same-site and carries the cookie. r=1 marks the reload so it
// cannot loop.
func (app *App) handleLogin(w http.ResponseWriter, r *http.Request) {
	next := safeNext(r.URL.Query().Get("next"))
	g := app.auth
	if g.Off() {
		http.Redirect(w, r, next, http.StatusSeeOther)
		return
	}
	tok := requestToken(r)
	if tok == "" && r.URL.Query().Get("r") != "1" {
		app.render(w, r, "login.html", map[string]any{
			"Mode":      "reload",
			"ReloadURL": "/login?next=" + url.QueryEscape(next) + "&r=1",
		})
		return
	}
	if tok != "" {
		switch g.Allowed(r.Context(), tok) {
		case moveAuthValid:
			http.Redirect(w, r, next, http.StatusSeeOther)
			return
		case moveAuthUnavailable:
			app.renderLogin(w, r, "unavailable", next, "")
			return
		}
	}
	app.renderLogin(w, r, "start", next, "")
}

// handleLoginChallenge is POST /login/challenge: Move shows a code.
func (app *App) handleLoginChallenge(w http.ResponseWriter, r *http.Request) {
	next := safeNext(r.FormValue("next"))
	if err := app.auth.Client.RequestCode(r.Context()); err != nil {
		app.logger.Warn("login: Move did not show a code", "err", err)
		app.renderLogin(w, r, "unavailable", next, "")
		return
	}
	app.renderLogin(w, r, "code", next, "")
}

func isSixDigits(s string) bool {
	if len(s) != 6 {
		return false
	}
	for _, c := range s {
		if c < '0' || c > '9' {
			return false
		}
	}
	return true
}

// handleLoginCode is POST /login/code: the user typed the code.
func (app *App) handleLoginCode(w http.ResponseWriter, r *http.Request) {
	next := safeNext(r.FormValue("next"))
	code := strings.TrimSpace(r.FormValue("code"))
	if !isSixDigits(code) {
		app.renderLogin(w, r, "code", next, "Enter the 6 digits shown on your Move.")
		return
	}
	res, err := app.auth.Client.SubmitCode(r.Context(), code)
	if err != nil {
		app.logger.Warn("login: Move did not take the code", "err", err)
		app.renderLogin(w, r, "unavailable", next, "")
		return
	}
	if res.Wrong {
		msg := "That code didn't match."
		switch {
		case res.RetriesLeft == 0:
			msg += " No attempts left: ask for a new code."
		case res.RetriesLeft > 0:
			msg += fmt.Sprintf(" %d attempts left.", res.RetriesLeft)
		}
		app.renderLogin(w, r, "code", next, msg)
		return
	}
	setTokenCookie(w, res)
	app.auth.Cache.remember(res.Token)
	http.Redirect(w, r, next, http.StatusSeeOther)
}

// setTokenCookie sets the same cookie Move Manager sets, so one sign-in
// covers both managers. Move's own attributes are used when it sent them.
func setTokenCookie(w http.ResponseWriter, res codeResult) {
	c := &http.Cookie{
		Name:     moveTokenCookie,
		Value:    res.Token,
		Path:     "/",
		MaxAge:   2592000,
		HttpOnly: true,
		SameSite: http.SameSiteStrictMode,
	}
	if res.Cookie != nil && res.Cookie.MaxAge > 0 {
		c.MaxAge = res.Cookie.MaxAge
	}
	http.SetCookie(w, c)
}
```

- [ ] **Step 5: Write the page**

`schwung-manager/templates/login.html`:

```html
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="utf-8">
    <meta name="viewport" content="width=device-width, initial-scale=1">
    {{if eq .Mode "reload"}}<meta http-equiv="refresh" content="0;url={{.ReloadURL}}">{{end}}
    <title>Sign in - Schwung Manager</title>
    <link rel="stylesheet" href="/static/style.css">
    <link rel="icon" href="/static/favicon.svg" type="image/svg+xml">
</head>
<body>
<main id="main-content" class="login">
    <h1>Schwung Manager</h1>

    {{if eq .Mode "reload"}}
    <p>Checking whether you're signed in. <a href="{{.ReloadURL}}">Continue</a></p>

    {{else if eq .Mode "unavailable"}}
    <h2>Can't check sign-in</h2>
    <p>Move Manager isn't answering, so Schwung Manager can't check who you are.
       This happens while Move is starting, and after some Move updates.</p>
    <p>Try again in a minute. If it keeps happening, sign-in can be switched off over SSH:</p>
    <pre><code>touch {{.OffFile}}</code></pre>
    <p>While that file exists, anyone on your network can use Schwung Manager. Delete it to switch sign-in back on.</p>
    <form method="post" action="/login/challenge">
        <input type="hidden" name="csrf_token" value="{{.CSRFToken}}">
        <input type="hidden" name="next" value="{{.Next}}">
        <button type="submit">Try again</button>
    </form>

    {{else if eq .Mode "code"}}
    <h2>Enter the code shown on your Move</h2>
    {{if .Message}}<p role="alert">{{.Message}}</p>{{end}}
    <form method="post" action="/login/code">
        <input type="hidden" name="csrf_token" value="{{.CSRFToken}}">
        <input type="hidden" name="next" value="{{.Next}}">
        <label for="code">6-digit code</label>
        <input id="code" name="code" inputmode="numeric" autocomplete="one-time-code"
               pattern="[0-9]{6}" maxlength="6" required autofocus>
        <button type="submit">Sign in</button>
    </form>
    <form method="post" action="/login/challenge">
        <input type="hidden" name="csrf_token" value="{{.CSRFToken}}">
        <input type="hidden" name="next" value="{{.Next}}">
        <button type="submit">Show a new code</button>
    </form>

    {{else}}
    <h2>Sign in</h2>
    <p>Schwung Manager uses the same sign-in as Move Manager. Press the button
       and your Move shows a 6-digit code.</p>
    <form method="post" action="/login/challenge">
        <input type="hidden" name="csrf_token" value="{{.CSRFToken}}">
        <input type="hidden" name="next" value="{{.Next}}">
        <button type="submit">Show code on Move</button>
    </form>
    {{end}}
</main>
</body>
</html>
```

- [ ] **Step 6: Run the tests to see them pass**

Run: `cd schwung-manager && go test -run 'TestLogin|TestSafeNext' -v .`
Expected: 8 tests PASS. If `TestLoginReloadsOnceForLinksFromOtherSites` fails on the escaped URL, print the body and match the exact escaping `html/template` produced for the `content` attribute; the URL must still be `/login?next=%2Ffiles` plus `r=1`.

- [ ] **Step 7: Run the whole suite**

Run: `cd schwung-manager && go vet ./... && go test ./...`
Expected: PASS (existing tests unaffected: routes are not wired yet).

- [ ] **Step 8: Commit**

```bash
git add schwung-manager/auth_login.go schwung-manager/auth_login_test.go schwung-manager/templates/login.html schwung-manager/main.go
git commit -m "manager: login page using Move's code-on-screen sign-in"
```

---

### Task 5: Wire it in, the escape-hatch banner, and CSRF for local requests

**Goal:** Every request goes through the gate, the login routes are registered, the banner shows while sign-in is off, and requests from the device itself skip CSRF.

**Files:**
- Modify: `schwung-manager/main.go` (flag, `App` construction, routes, middleware order, `render`)
- Modify: `schwung-manager/templates/base.html` (banner after the repair banner)
- Modify: `schwung-manager/middleware/security.go` (CSRF skips loopback)
- Test: `schwung-manager/auth_wiring_test.go`, `schwung-manager/middleware/security_test.go`

**Acceptance Criteria:**
- [ ] `-move-api` flag, default `http://127.0.0.1`
- [ ] Middleware order, outermost first: `SecurityHeaders`, `CSRF`, `AuthGate`, `PathTraversalProtection`, mux
- [ ] Routes: `GET /login`, `POST /login/challenge`, `POST /login/code`
- [ ] Every page rendered through `base.html` shows a `role="alert"` banner naming `manager_auth_off` while the file exists, and no banner otherwise
- [ ] A POST from `127.0.0.1` with no CSRF token is accepted; the same POST from a network address is still refused with 403

**Verify:** `cd schwung-manager && go vet ./... && go test ./...` → PASS

**Steps:**

- [ ] **Step 1: Write the failing tests**

`schwung-manager/auth_wiring_test.go`:

```go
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
```

Add to `schwung-manager/middleware/security_test.go` (create the file if it does not exist, `package middleware`, importing `net/http`, `net/http/httptest`, `testing`):

```go
func TestCSRFSkipsRequestsFromTheDevice(t *testing.T) {
	ok := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.WriteHeader(200) })
	h := CSRFProtectionWithExemptions(ok, []string{"/ws/"})

	req := httptest.NewRequest("POST", "/api/show-rebooting", nil)
	req.RemoteAddr = "127.0.0.1:40000"
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if rec.Code != 200 {
		t.Errorf("local POST: status %d, want 200", rec.Code)
	}

	req = httptest.NewRequest("POST", "/api/show-rebooting", nil)
	req.RemoteAddr = "192.168.1.50:40000"
	rec = httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if rec.Code != 403 {
		t.Errorf("network POST without token: status %d, want 403", rec.Code)
	}
}
```

- [ ] **Step 2: Run the tests to see them fail**

Run: `cd schwung-manager && go test -run 'TestRenderSaysWhenSignInIsOff|TestBaseLayoutHasSignInOffBanner' -v . && go test -run 'TestCSRFSkips' -v ./middleware/`
Expected: both banner tests FAIL (no `AuthOff`, no banner in base.html), `TestCSRFSkipsRequestsFromTheDevice` FAIL (local POST 403).

- [ ] **Step 3: CSRF skips the device itself**

In `schwung-manager/middleware/security.go`, add `"net"` to the imports, and at the top of the handler returned by `CSRFProtectionWithExemptions`, before the exempt-prefix loop:

```go
		// A request from the device itself cannot be a cross-site request:
		// CSRF protects a browser on another machine. Skipping it lets
		// tools on the Move (install.sh over SSH, the shadow UI) POST.
		if host, _, err := net.SplitHostPort(r.RemoteAddr); err == nil {
			if ip := net.ParseIP(host); ip != nil && ip.IsLoopback() {
				next.ServeHTTP(w, r)
				return
			}
		}
```

- [ ] **Step 4: The banner**

In `schwung-manager/main.go`, in `render()`, after the `data["BetaEnabled"] = ...` line:

```go
	// While the escape hatch is on, every page says so.
	data["AuthOff"] = app.auth != nil && app.auth.Off()
```

In `schwung-manager/templates/base.html`, after `{{if needsRepair}}{{template "repair_banner" .}}{{end}}`:

```html
    {{if .AuthOff}}
    <div class="repair-banner" role="alert">
        <div class="repair-banner-inner">
            <strong>Sign-in is switched off.</strong>
            Anyone on your network can use Schwung Manager. Delete
            <code>/data/UserData/schwung/manager_auth_off</code> to switch it back on.
        </div>
    </div>
    {{end}}
```

- [ ] **Step 5: Wire the gate**

In `schwung-manager/main.go`:

With the other flags (after `displayBackend`):

```go
	moveAPI := flag.String("move-api", "http://127.0.0.1", "Move Manager's API, for sign-in")
```

In the `app := &App{...}` literal, add:

```go
		auth:         NewAuthGate(NewMoveAuthClient(*moveAPI), filepath.Join(basePath, "manager_auth_off")),
```

After `mux.HandleFunc("GET /{$}", app.handleHome)`:

```go
	// Sign-in (Move Manager's code flow). Exempt from the gate itself.
	mux.HandleFunc("GET /login", app.handleLogin)
	mux.HandleFunc("POST /login/challenge", app.handleLoginChallenge)
	mux.HandleFunc("POST /login/code", app.handleLoginCode)
```

Replace the middleware block:

```go
	var handler http.Handler = mux
	handler = middleware.PathTraversalProtection(allowedRoots)(handler)
	handler = middleware.CSRFProtectionWithExemptions(handler, []string{"/ws/"})
	handler = middleware.SecurityHeaders(handler)
```

with:

```go
	// Outermost first: SecurityHeaders, CSRF, sign-in, path checks, routes.
	// CSRF sits outside the sign-in gate so the login page's GET gets its
	// csrf_token cookie before the form posts.
	var handler http.Handler = mux
	handler = middleware.PathTraversalProtection(allowedRoots)(handler)
	handler = app.auth.Middleware(handler)
	handler = middleware.CSRFProtectionWithExemptions(handler, []string{"/ws/"})
	handler = middleware.SecurityHeaders(handler)
```

If `filepath` is not yet imported in `main.go`, it is: `loadTemplates` uses `filepath.Base`.

- [ ] **Step 6: Run the tests to see them pass**

Run: `cd schwung-manager && go vet ./... && go test ./...`
Expected: PASS, including `TestRenderSaysWhenSignInIsOff`, `TestBaseLayoutHasSignInOffBanner` and `TestCSRFSkipsRequestsFromTheDevice`.

- [ ] **Step 7: Commit**

```bash
git add schwung-manager/main.go schwung-manager/templates/base.html schwung-manager/middleware/security.go schwung-manager/middleware/security_test.go schwung-manager/auth_wiring_test.go
git commit -m "manager: put sign-in in front of every route; local requests skip CSRF"
```

---

### Task 6: install.sh shows "Rebooting Move..." from the device

**Goal:** The installer's best-effort "Rebooting Move..." call runs on the Move over SSH, so it passes CSRF and sign-in (it was refused by CSRF before this change).

**Files:**
- Modify: `scripts/install.sh` (the `curl ... /api/show-rebooting` line in `reboot_and_wait_for_shim`, currently line 515)
- Test: `tests/host/test_install_show_rebooting_local.sh` (new)

**Acceptance Criteria:**
- [ ] `install.sh` no longer POSTs to `http://${hostname}:7700/api/show-rebooting` from the computer
- [ ] It runs `wget` against `http://127.0.0.1:7700/api/show-rebooting` on the device through `$ssh_ableton`, still best-effort
- [ ] The new test fails on the old line and passes on the new one

**Verify:** `bash tests/host/test_install_show_rebooting_local.sh` → `PASS`

**Steps:**

- [ ] **Step 1: Write the failing test**

`tests/host/test_install_show_rebooting_local.sh`:

```bash
#!/usr/bin/env bash
# The "Rebooting Move..." overlay must be requested ON the device: from the
# computer the POST has no CSRF token and no sign-in, so it is refused.
set -euo pipefail
cd "$(dirname "$0")/../.."
f=scripts/install.sh

if grep -nE 'curl[^#]*http://\$\{hostname\}:7700/api/show-rebooting' "$f"; then
  echo "FAIL: install.sh still POSTs show-rebooting from the computer"
  exit 1
fi
if ! grep -qE 'ssh_ableton[^#]*127\.0\.0\.1:7700/api/show-rebooting' "$f"; then
  echo "FAIL: install.sh does not request show-rebooting on the device"
  exit 1
fi
echo "PASS"
```

Run: `chmod +x tests/host/test_install_show_rebooting_local.sh && bash tests/host/test_install_show_rebooting_local.sh`
Expected: `FAIL: install.sh still POSTs show-rebooting from the computer`

- [ ] **Step 2: Change the call**

In `scripts/install.sh`, replace:

```bash
  curl -s -m 3 -X POST "http://${hostname}:7700/api/show-rebooting" >/dev/null 2>&1 || true
```

with:

```bash
  # On the device: a request from 127.0.0.1 passes the manager's CSRF check
  # and its sign-in, which a POST from this computer does not.
  $ssh_ableton "wget -q -T 3 -O /dev/null --post-data='' http://127.0.0.1:7700/api/show-rebooting" >/dev/null 2>&1 || true
```

Check that `$ssh_ableton` is defined before `reboot_and_wait_for_shim` is first called (search `ssh_ableton=` in the file). If it is defined later, move nothing: the function body only runs when called, after setup.

- [ ] **Step 3: Run the test**

Run: `bash tests/host/test_install_show_rebooting_local.sh`
Expected: `PASS`

Run the host suite CI gates: `for t in tests/host/*.sh; do bash "$t" >/dev/null 2>&1 || echo "FAIL $t"; done`
Expected: no `FAIL` lines that were not failing before this change (compare with `git stash` if unsure).

- [ ] **Step 4: Commit**

```bash
git add scripts/install.sh tests/host/test_install_show_rebooting_local.sh
git commit -m "install.sh: ask for the reboot screen on the device"
```

---

### Task 7: Docs

**Goal:** Users, tool authors and future sessions know how sign-in works and how to switch it off.

**Files:**
- Modify: `CLAUDE.md` (section `## Module Install / Update`)
- Modify: `docs/plans/2026-12-10-manager-login-design.md` (Docs section)
- Modify (sibling repo, separate PR): `../schwung-catalog-site/manual.html`

**Acceptance Criteria:**
- [ ] `CLAUDE.md` has a paragraph on sign-in under "Module Install / Update": Move's cookie, local exemption, header for tools, `manager_auth_off`
- [ ] The design doc's Docs section matches what was done (no Connect-screen change)
- [ ] The manual says how to sign in and how to switch sign-in off, in a separate catalog-site PR

**Verify:** `grep -n 'manager_auth_off' CLAUDE.md ../schwung-catalog-site/manual.html` → a hit in each

**Steps:**

- [ ] **Step 1: CLAUDE.md**

In `CLAUDE.md`, under `## Module Install / Update`, after the paragraph that starts "**schwung-manager (web UI at `http://move.local:7700`) is the single install/update path**", add:

```markdown
**schwung-manager requires Move Manager's sign-in** for every request from the
network. It accepts Move's own cookie, `Ableton-Challenge-Response-Token` (30
days, `SameSite=Strict`, host-only, so a sign-in at `move.local` also covers
`move.local:7700`), checks it against `GET 127.0.0.1/api/v1/system/version`,
and remembers a yes for 5 minutes. `/login` runs Move's code-on-screen flow
and sets that cookie. Requests from the device itself (127.0.0.1) skip both
sign-in and CSRF: Pung Sync, `install.sh` over SSH and the shadow UI rely on
that. A tool on the network sends the token as an
`Ableton-Challenge-Response-Token` header and gets 401 JSON without it.
**Escape hatch:** `touch /data/UserData/schwung/manager_auth_off` over SSH
switches sign-in off (every page then shows a banner). Design:
`docs/plans/2026-12-10-manager-login-design.md`.
```

- [ ] **Step 2: Design doc**

In `docs/plans/2026-12-10-manager-login-design.md`, replace the `## Docs` section body with:

```markdown
`CLAUDE.md` (Module Install / Update) and the manual
(`../schwung-catalog-site/manual.html`): how signing in works, and the escape
hatch. The Connect screen is unchanged: it shows the address, and the login
page explains the code.
```

- [ ] **Step 3: Commit in this repo**

```bash
git add CLAUDE.md docs/plans/2026-12-10-manager-login-design.md
git commit -m "docs: schwung-manager sign-in"
```

- [ ] **Step 4: The manual (catalog-site repo)**

In `../schwung-catalog-site`, create a branch `docs/manager-sign-in` from its `main` in a worktree, find the manual's Schwung Manager section (`grep -n 'Schwung Manager' manual.html`), and add after its first paragraph:

```html
<p><strong>Signing in.</strong> Schwung Manager uses the same sign-in as Move
Manager. If you're signed in to Move Manager at <code>move.local</code> in the
same browser, you go straight in. Otherwise press <em>Show code on Move</em>
and type the 6-digit code your Move shows. A sign-in lasts 30 days.</p>
<p>If sign-in stops working (for example after a Move update changes Move
Manager), you can switch it off over SSH with
<code>touch /data/UserData/schwung/manager_auth_off</code>. While that file
exists, anyone on your network can use Schwung Manager; delete it to switch
sign-in back on.</p>
```

Commit (`docs: Schwung Manager sign-in`) and open a PR in that repo. Do not merge it before the host release that ships sign-in.

---

### Task 8: Device verification

**Goal:** Sign-in works end to end on Charles's Move, and nothing that talks to the manager from the device broke.

> **USER-ORDERED GATE — NON-SKIPPABLE.** This task was requested by the user in the current conversation. It MUST NOT be closed by walking around it, by declaring it "verified inline", or by substituting a cheaper check. Close only after every item in `acceptanceCriteria` has been re-validated independently, with output captured.

**Files:**
- None changed. Deploy with `./scripts/install.sh local --skip-modules --skip-confirmation` after asking Charles (deploying needs his OK).

**Acceptance Criteria:**
- [ ] From the Mac, `curl -s -o /dev/null -w '%{http_code}' http://move.local:7700/api/modules` prints `401`
- [ ] From the Mac, the same call with `-H "Ableton-Challenge-Response-Token: <valid token>"` prints `200`
- [ ] On the device, `wget -q -O - http://127.0.0.1:7700/api/modules | head -c 100` prints JSON (local exemption)
- [ ] A fresh browser profile opening `http://move.local:7700/` lands on the login page; "Show code on Move" puts a code on the Move's screen; typing it lands on `/modules`; `http://move.local/` (Move Manager) is then signed in without a code
- [ ] The wrong-code response from Move on real firmware is recognised: a wrong code shows "That code didn't match" (record the status code and `X-Retries-Left` Move actually sent)
- [ ] A browser signed in to Move Manager first opens `http://move.local:7700/` with no prompt
- [ ] A link from another site (open `https://schwung.dev` or any page with a link to `http://move.local:7700/`) reaches the manager with no prompt when signed in
- [ ] Opening `http://<device IP>:7700/` asks for a code once
- [ ] `touch /data/UserData/schwung/manager_auth_off` lets the Mac's `curl .../api/modules` through with `200` within 5 seconds, and pages show the banner; deleting it brings back `401`
- [ ] Pung Sync, if installed, still works; the Remote UI page in a signed-in browser still connects to `/ws/remote-ui`
- [ ] `install.sh local` shows "Rebooting Move..." on the device during its reboot

**Verify:** each item above, output captured in the task notes; hand Charles the pass/fail list for the browser items he runs himself.

**Steps:**

- [ ] **Step 1:** Ask Charles before deploying. Deploy with `./scripts/install.sh local --skip-modules --skip-confirmation` from the worktree after `./scripts/build.sh`.
- [ ] **Step 2:** Run the `curl` and `wget` checks above and record the output.
- [ ] **Step 3:** Get a token for the header check with Move's own flow: `curl -s -X POST http://move.local/api/v1/challenge`, ask Charles for the code on screen, then `curl -s -i -X POST http://move.local/api/v1/challenge-response -H 'Content-Type: application/json' -d '{"secret":"<code>"}'`. Do not paste the token into chat or commit it.
- [ ] **Step 4:** Give Charles the browser checklist (fresh profile, Move Manager first, link from another site, IP address, wrong code) and record his pass/fail answers.
- [ ] **Step 5:** Check the escape hatch both ways and remove the file afterwards.
- [ ] **Step 6:** If the wrong-code status differs from 400/401/403, update `SubmitCode`'s case list and its test, commit `manager: recognise Move's wrong-code answer`, and rerun Steps 2–4.
- [ ] **Step 7:** Push the branch and open a PR (`gh pr create`), no generated footer, body summarising the change and the device results. CI must be green before merge.
