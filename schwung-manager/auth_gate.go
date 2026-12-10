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

	// ShowMoveScreen, if set, is called once Move has shown a code, so that
	// Schwung's screen steps aside and the code can be read. See
	// stepAsideForCode for how often.
	ShowMoveScreen func()

	now        func() time.Time
	offMu      sync.Mutex
	offChecked time.Time
	offVal     bool

	asideMu   sync.Mutex
	asideLast time.Time
}

// moveScreenInterval is the least time between two screen hand-overs.
// /login/challenge needs no sign-in, so without a limit anyone on the
// network could keep pulling Schwung's screen away.
const moveScreenInterval = 30 * time.Second

// stepAsideForCode calls ShowMoveScreen unless it was called in the last
// moveScreenInterval. It reports whether it called it.
func (g *AuthGate) stepAsideForCode() bool {
	if g.ShowMoveScreen == nil {
		return false
	}
	g.asideMu.Lock()
	now := g.now()
	if !g.asideLast.IsZero() && now.Sub(g.asideLast) < moveScreenInterval {
		g.asideMu.Unlock()
		return false
	}
	g.asideLast = now
	g.asideMu.Unlock()
	g.ShowMoveScreen()
	return true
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
