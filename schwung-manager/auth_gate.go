// schwung-manager/auth_gate.go
package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"log/slog"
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

	throttle *loginThrottle

	// For the host check while sign-in is off; tests replace them.
	hostname     func() (string, error)
	interfaceIPs func() []net.IP

	probeMu     sync.Mutex
	probeAt     time.Time
	probeBad    bool // Move answered 200 for a random token
	probeLogged bool
}

// moveProbeInterval is how long a probe's answer is kept.
const moveProbeInterval = 5 * time.Minute

// MoveChecksTokens reports whether Move's token check can be trusted: Move
// must refuse a random token it never issued. It asks at most every
// moveProbeInterval. While Move accepts the random token, sign-in is treated
// as impossible to check, so a junk token cannot pass. A probe that gets no
// clear answer changes nothing and is tried again on the next call.
func (g *AuthGate) MoveChecksTokens(ctx context.Context) bool {
	g.probeMu.Lock()
	defer g.probeMu.Unlock()
	now := g.now()
	if !g.probeAt.IsZero() && now.Sub(g.probeAt) < moveProbeInterval {
		return !g.probeBad
	}
	b := make([]byte, 32)
	if _, err := rand.Read(b); err != nil {
		return !g.probeBad
	}
	switch g.Client.Check(ctx, hex.EncodeToString(b)) {
	case moveAuthValid:
		g.probeBad, g.probeAt = true, now
		if !g.probeLogged {
			slog.Error("sign-in: Move accepted a random token, so it cannot check sign-in; network requests are refused until it stops")
			g.probeLogged = true
		}
	case moveAuthInvalid:
		if g.probeBad {
			slog.Info("sign-in: Move refuses random tokens again")
		}
		g.probeBad, g.probeAt, g.probeLogged = false, now, false
	}
	return !g.probeBad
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
		Client:   client,
		Cache:    newTokenCache(5*time.Minute, 256, time.Now),
		OffFile:  offFile,
		now:      time.Now,
		throttle: newLoginThrottle(),

		hostname:     os.Hostname,
		interfaceIPs: deviceIPs,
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
	if !g.MoveChecksTokens(ctx) {
		return moveAuthUnavailable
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
		if isLocalRequest(r) {
			next.ServeHTTP(w, r)
			return
		}
		if g.Off() {
			// Sign-in is off, so nothing else stops a DNS-rebinding page
			// (a name the attacker controls, resolving to this Move) from
			// using the manager through a browser on the network.
			if !g.ownHostName(r.Host) {
				http.Error(w, "This address is not this Move. Use move.local or its IP address.",
					http.StatusMisdirectedRequest)
				return
			}
			next.ServeHTTP(w, r)
			return
		}
		if authExemptPath(r.URL.Path) {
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

// ownHostName reports whether a request's Host names this device: move.local,
// <hostname>.local, localhost, or one of its own IP addresses.
func (g *AuthGate) ownHostName(hostport string) bool {
	host := hostport
	if h, _, err := net.SplitHostPort(hostport); err == nil {
		host = h
	}
	host = strings.TrimSuffix(strings.ToLower(strings.Trim(host, "[]")), ".")
	switch host {
	case "move.local", "localhost":
		return true
	}
	if name, err := g.hostname(); err == nil && name != "" && host == strings.ToLower(name)+".local" {
		return true
	}
	ip := net.ParseIP(host)
	if ip == nil {
		return false
	}
	if ip.IsLoopback() {
		return true
	}
	for _, own := range g.interfaceIPs() {
		if own.Equal(ip) {
			return true
		}
	}
	return false
}

// deviceIPs is every address on this device's interfaces.
func deviceIPs() []net.IP {
	addrs, err := net.InterfaceAddrs()
	if err != nil {
		return nil
	}
	var ips []net.IP
	for _, a := range addrs {
		if n, ok := a.(*net.IPNet); ok {
			ips = append(ips, n.IP)
		}
	}
	return ips
}

func writeAuthJSON(w http.ResponseWriter, status int, body string) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	w.Write([]byte(body))
}
