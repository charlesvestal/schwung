// schwung-manager/auth_login.go
package main

import (
	"fmt"
	"net/http"
	"net/url"
	"path"
	"strings"
)

const loginDefaultNext = "/modules"

// safeNext keeps a post-login destination on this manager, so the login
// page cannot be used to send someone elsewhere.
//
// http.Redirect runs path.Clean on the path after this check, so the check
// is made on the cleaned path, and the cleaned form is what is returned:
// "/x/../\\evil.example" cleans to "/\\evil.example", which a browser reads as
// "//evil.example". No backslash is allowed anywhere, raw or %5C-encoded.
func safeNext(s string) string {
	if s == "" || s[0] != '/' || strings.Contains(s, `\`) {
		return loginDefaultNext
	}
	u, err := url.Parse(s)
	if err != nil || u.Scheme != "" || u.Host != "" || strings.Contains(u.Path, `\`) {
		return loginDefaultNext
	}
	p, query := s, ""
	if i := strings.Index(s, "?"); i >= 0 {
		p, query = s[:i], s[i:]
	}
	clean := path.Clean(p)
	if strings.HasSuffix(p, "/") && clean != "/" {
		clean += "/" // http.Redirect keeps a trailing slash too
	}
	if strings.HasPrefix(clean, "//") || strings.HasPrefix(clean, "/login") {
		return loginDefaultNext
	}
	return clean + query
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
//
// A GET never asks Move for a code: any web page can send one (an <img>),
// and a code also moves Schwung's screen aside. The page posts to
// /login/challenge from its own script as soon as it loads, so, like Move
// Manager's page, the code still appears without a click. Without scripts it
// shows a "Show code on Move" button.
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

// sameOriginPost reports whether a request comes from a page of this
// manager: Sec-Fetch-Site, when the browser sends it, says same-origin, and
// Origin, when sent, is exactly this scheme, host and port. Another port on
// the same host (Move Manager on 80, a module's own server) is a different
// origin.
func sameOriginPost(r *http.Request) bool {
	if s := r.Header.Get("Sec-Fetch-Site"); s != "" && s != "same-origin" {
		return false
	}
	if o := r.Header.Get("Origin"); o != "" && o != "http://"+r.Host {
		return false
	}
	return true
}

// handleLoginChallenge is POST /login/challenge: the login page's own request
// for a code, and "Show a new code". The route is POST only and CSRF applies.
func (app *App) handleLoginChallenge(w http.ResponseWriter, r *http.Request) {
	if !sameOriginPost(r) {
		http.Error(w, "Forbidden: not from this page", http.StatusForbidden)
		return
	}
	next := safeNext(r.FormValue("next"))
	if !app.auth.throttle.allowChallenge(clientIP(r), app.auth.now()) {
		app.renderLogin(w, r, "code", next, "A code was just shown. Check your Move.")
		return
	}
	app.showCode(w, r, next)
}

// showCode asks Move to show a code and renders the code form.
func (app *App) showCode(w http.ResponseWriter, r *http.Request, next string) {
	if err := app.auth.Client.RequestCode(r.Context()); err != nil {
		app.logger.Warn("login: Move did not show a code", "err", err)
		app.renderLogin(w, r, "unavailable", next, "")
		return
	}
	// Move draws the code on its own screen, which Schwung may be covering.
	// Only now that Move has shown one, and at most every 30 s: this route
	// needs no sign-in.
	app.auth.stepAsideForCode()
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
	ip, now := clientIP(r), app.auth.now()
	if ok, global := app.auth.throttle.allowCode(ip, now); !ok {
		msg := "Too many wrong codes. Wait a little, then try again."
		if global {
			msg = "Too many wrong codes on this Move in the last hour. Try again later."
		}
		app.renderLogin(w, r, "code", next, msg)
		return
	}
	res, err := app.auth.Client.SubmitCode(r.Context(), code)
	if err != nil {
		app.logger.Warn("login: Move did not take the code", "err", err)
		app.renderLogin(w, r, "unavailable", next, "")
		return
	}
	if res.Wrong {
		app.auth.throttle.wrongCode(ip, now)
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
	app.auth.throttle.rightCode(ip)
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
