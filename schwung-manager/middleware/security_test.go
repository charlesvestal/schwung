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
