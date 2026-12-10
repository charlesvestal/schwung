package middleware

import (
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"net"
	"net/http"
	"net/url"
	"path/filepath"
	"strings"
)

// ValidatePath resolves the given path and ensures it falls within one of the
// allowed root directories. It returns the cleaned absolute path or an error.
func ValidatePath(path string, allowedRoots []string) (string, error) {
	if path == "" {
		return "", fmt.Errorf("empty path")
	}

	cleaned := filepath.Clean(path)

	// Reject any path that still contains ".." after cleaning.
	if strings.Contains(cleaned, "..") {
		return "", fmt.Errorf("path contains disallowed traversal component")
	}

	// Must be absolute.
	if !filepath.IsAbs(cleaned) {
		return "", fmt.Errorf("path must be absolute")
	}

	for _, root := range allowedRoots {
		root = filepath.Clean(root)
		// Ensure the root ends with a separator so "/data/UserDataX" doesn't
		// match root "/data/UserData".
		rootPrefix := root
		if !strings.HasSuffix(rootPrefix, string(filepath.Separator)) {
			rootPrefix += string(filepath.Separator)
		}
		if cleaned == root || strings.HasPrefix(cleaned, rootPrefix) {
			return cleaned, nil
		}
	}

	return "", fmt.Errorf("path %q is not within any allowed root", cleaned)
}

// PathTraversalProtection returns middleware that validates the "path" query
// parameter and form value against the allowed root directories.
func PathTraversalProtection(allowedRoots []string) func(http.Handler) http.Handler {
	return func(next http.Handler) http.Handler {
		return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			// Check query parameter.
			if p := r.URL.Query().Get("path"); p != "" {
				if _, err := ValidatePath(p, allowedRoots); err != nil {
					http.Error(w, "Forbidden: "+err.Error(), http.StatusForbidden)
					return
				}
			}

			// For POST requests, check form values if the form was already parsed
			// (by CSRF middleware). Don't call ParseForm on multipart — it may
			// interfere with file uploads.
			if r.Method == http.MethodPost && r.Form != nil {
				if p := r.FormValue("path"); p != "" {
					if _, err := ValidatePath(p, allowedRoots); err != nil {
						http.Error(w, "Forbidden: "+err.Error(), http.StatusForbidden)
						return
					}
				}
				if p := r.FormValue("dest"); p != "" {
					if _, err := ValidatePath(p, allowedRoots); err != nil {
						http.Error(w, "Forbidden: "+err.Error(), http.StatusForbidden)
						return
					}
				}
			}

			next.ServeHTTP(w, r)
		})
	}
}

// SecurityHeaders adds defense-in-depth response headers on every response.
//
//   - X-Frame-Options: DENY blocks the manager from being embedded in an
//     iframe (clickjacking defense — prevents another LAN page from
//     overlaying UI to capture keystrokes in password fields).
//   - X-Content-Type-Options: nosniff prevents MIME-sniffing attacks.
//   - Referrer-Policy: same-origin keeps manager URLs out of the Referer of
//     any request to another site. It must NOT be no-referrer: under
//     no-referrer browsers send `Origin: null` on the manager's own form
//     posts, and the origin check in CSRF refuses them (every form broke).
//
// These are defense in depth on top of CSRF. They do NOT make HTTP
// confidential — the manager still serves over plain HTTP on the LAN.
// Treat the local network as the trust boundary for any secrets typed
// into the config page.
func SecurityHeaders(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		h := w.Header()
		h.Set("X-Frame-Options", "DENY")
		h.Set("X-Content-Type-Options", "nosniff")
		h.Set("Referrer-Policy", "same-origin")
		next.ServeHTTP(w, r)
	})
}

// generateCSRFToken creates a cryptographically random hex token.
func generateCSRFToken() string {
	b := make([]byte, 32)
	if _, err := rand.Read(b); err != nil {
		// Fallback — this should never happen.
		return "fallback-csrf-token"
	}
	return hex.EncodeToString(b)
}

// fromThisOrigin checks where a browser says a request comes from. A page on
// another port of the same host (Move Manager on 80, a module's own server) is
// same-site: the browser sends this manager's cookies with its requests, and
// the csrf_token cookie is readable by its scripts. So the double-submit
// token alone is not enough. Origin, when sent, must be exactly this scheme,
// host and port; without it, Referer is held to the same rule. A client that
// sends neither (curl, a script) is left to the token check.
func fromThisOrigin(r *http.Request) bool {
	want := "http://" + r.Host
	if o := r.Header.Get("Origin"); o != "" {
		return o == want
	}
	if ref := r.Header.Get("Referer"); ref != "" {
		u, err := url.Parse(ref)
		return err == nil && u.Scheme+"://"+u.Host == want
	}
	return true
}

// CSRFProtection is middleware that enforces a simple double-submit cookie
// pattern for state-changing requests.
//
// On every request it ensures a csrf_token cookie exists. For POST/PUT/DELETE
// requests it compares the cookie value against a form field or header named
// "csrf_token" / "X-CSRF-Token".
func CSRFProtection(next http.Handler) http.Handler {
	return CSRFProtectionWithExemptions(next, nil)
}

// CSRFProtectionWithExemptions works like CSRFProtection but skips enforcement
// for request paths that begin with any of the given prefixes. This is needed
// for WebSocket upgrade endpoints which cannot carry CSRF tokens.
func CSRFProtectionWithExemptions(next http.Handler, exemptPrefixes []string) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		// A request from the device itself cannot be a cross-site request:
		// CSRF protects a browser on another machine. Skipping it lets
		// tools on the Move (install.sh over SSH, the shadow UI) POST.
		if host, _, err := net.SplitHostPort(r.RemoteAddr); err == nil {
			if ip := net.ParseIP(host); ip != nil && ip.IsLoopback() {
				next.ServeHTTP(w, r)
				return
			}
		}

		// Skip CSRF entirely for exempt paths (e.g. WebSocket endpoints).
		for _, prefix := range exemptPrefixes {
			if strings.HasPrefix(r.URL.Path, prefix) {
				next.ServeHTTP(w, r)
				return
			}
		}

		cookie, err := r.Cookie("csrf_token")
		if err != nil || cookie.Value == "" {
			token := generateCSRFToken()
			http.SetCookie(w, &http.Cookie{
				Name:     "csrf_token",
				Value:    token,
				Path:     "/",
				HttpOnly: false, // JS needs to read it for HTMX
				SameSite: http.SameSiteStrictMode,
			})
			cookie = &http.Cookie{Name: "csrf_token", Value: token}
			// Make the freshly generated token visible to downstream
			// handlers (e.g. render() reads r.Cookie to embed CSRFToken
			// in form fields). Without this, the very first GET renders
			// an empty token and the next POST 403s.
			r.AddCookie(cookie)
		}

		// For state-changing methods, verify the origin and the token.
		if r.Method == http.MethodPost || r.Method == http.MethodPut || r.Method == http.MethodDelete {
			if !fromThisOrigin(r) {
				http.Error(w, "Forbidden: request from another origin", http.StatusForbidden)
				return
			}
			var submitted string

			// Check header first (JS fetch / HTMX sends via header).
			submitted = r.Header.Get("X-CSRF-Token")

			// Fall back to form field.
			if submitted == "" {
				// Parse the form to get csrf_token field.
				if strings.HasPrefix(r.Header.Get("Content-Type"), "multipart/form-data") {
					// Past 1 MB, files go to disk in os.TempDir(), which
					// main() points at /data/UserData (never /tmp).
					r.ParseMultipartForm(1 << 20)
				} else {
					r.ParseForm()
				}
				submitted = r.FormValue("csrf_token")
			}

			if submitted == "" || submitted != cookie.Value {
				http.Error(w, "Forbidden: invalid CSRF token", http.StatusForbidden)
				return
			}
		}

		next.ServeHTTP(w, r)
	})
}
