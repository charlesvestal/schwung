package middleware

import (
	"net/http"
	"net/http/httptest"
	"testing"
)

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

// A page on another port of the same host (Move Manager on 80, a module's
// own server) is same-site, so the browser sends the cookies, and the
// csrf_token cookie is readable by script. State-changing requests from the
// network must come from this exact origin.
func TestCSRFRequiresThisOrigin(t *testing.T) {
	ok := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.WriteHeader(200) })
	h := CSRFProtectionWithExemptions(ok, []string{"/ws/"})
	post := func(remote, origin, referer string) int {
		req := httptest.NewRequest("POST", "http://move.local:7700/files/delete", nil)
		req.RemoteAddr = remote
		req.AddCookie(&http.Cookie{Name: "csrf_token", Value: "c"})
		req.Header.Set("X-CSRF-Token", "c")
		if origin != "" {
			req.Header.Set("Origin", origin)
		}
		if referer != "" {
			req.Header.Set("Referer", referer)
		}
		rec := httptest.NewRecorder()
		h.ServeHTTP(rec, req)
		return rec.Code
	}
	lan := "192.168.1.50:40000"
	for _, c := range []struct {
		name, remote, origin, referer string
		want                          int
	}{
		{"same origin", lan, "http://move.local:7700", "", 200},
		{"other port", lan, "http://move.local", "", 403},
		{"port 80 named", lan, "http://move.local:80", "", 403},
		{"other host", lan, "http://evil.example", "", 403},
		{"https", lan, "https://move.local:7700", "", 403},
		{"null", lan, "null", "", 403},
		{"referer same origin", lan, "", "http://move.local:7700/modules", 200},
		{"referer other port", lan, "", "http://move.local:7720/x", 403},
		{"origin wins over referer", lan, "http://move.local", "http://move.local:7700/x", 403},
		{"neither (scripts)", lan, "", "", 200},
		{"device", "127.0.0.1:40000", "http://evil.example", "", 200},
	} {
		if got := post(c.remote, c.origin, c.referer); got != c.want {
			t.Errorf("%s: status %d, want %d", c.name, got, c.want)
		}
	}
}

// Under no-referrer browsers send `Origin: null` on the manager's own form
// posts, which the origin check refuses: every form in the manager broke.
func TestSecurityHeadersKeepSameOriginReferrer(t *testing.T) {
	rec := httptest.NewRecorder()
	SecurityHeaders(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {})).
		ServeHTTP(rec, httptest.NewRequest("GET", "/", nil))
	if got := rec.Header().Get("Referrer-Policy"); got != "same-origin" {
		t.Errorf("Referrer-Policy = %q, want same-origin", got)
	}
}
