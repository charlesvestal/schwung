package main

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
)

// fakeMove stands in for Move Manager's sign-in API on port 80.
// The valid token is "good-token"; the valid code is "123456".
type fakeMove struct {
	checks     atomic.Int32 // checks of a real token (not the manager's probes)
	probes     atomic.Int32 // checks of a random 64-hex probe token
	challenges atomic.Int32
	codes      atomic.Int32 // codes submitted to Move
	broken     atomic.Bool  // every check answers 500
	acceptAny  atomic.Bool  // the version endpoint answers 200 to any token
}

func isProbeToken(tok string) bool {
	if len(tok) != 64 {
		return false
	}
	for _, c := range tok {
		if !strings.ContainsRune("0123456789abcdef", c) {
			return false
		}
	}
	return true
}

func newFakeMove(t *testing.T) (*fakeMove, *httptest.Server) {
	t.Helper()
	f := &fakeMove{}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /api/v1/system/version", func(w http.ResponseWriter, r *http.Request) {
		tok := r.Header.Get(moveTokenCookie)
		if c, err := r.Cookie(moveTokenCookie); tok == "" && err == nil {
			tok = c.Value
		}
		if isProbeToken(tok) {
			f.probes.Add(1)
		} else {
			f.checks.Add(1)
		}
		if f.broken.Load() {
			w.WriteHeader(http.StatusInternalServerError)
			return
		}
		if tok == "good-token" || f.acceptAny.Load() {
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
		f.codes.Add(1)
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
