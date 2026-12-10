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
		"Mode":    mode, // reload | code | unavailable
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
// After that, like Move Manager's own page, opening the page asks Move for a
// code: there is no separate "show code" step.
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
	// GET routes also answer HEAD, and a HEAD must not put a code on Move.
	if r.Method == http.MethodHead {
		return
	}
	app.showCode(w, r, next)
}

// handleLoginChallenge is POST /login/challenge: "Show a new code".
func (app *App) handleLoginChallenge(w http.ResponseWriter, r *http.Request) {
	app.showCode(w, r, safeNext(r.FormValue("next")))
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
