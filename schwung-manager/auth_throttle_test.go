package main

import (
	"fmt"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"
)

func throttleApp(t *testing.T) (*App, *fakeMove, *time.Time) {
	t.Helper()
	app, f := newLoginTestApp(t)
	clk := time.Unix(1_000_000, 0)
	app.auth.now = func() time.Time { return clk }
	return app, f, &clk
}

func challengeFrom(app *App, ip string) string {
	req := postForm("/login/challenge", url.Values{})
	req.RemoteAddr = ip + ":5000"
	rec := httptest.NewRecorder()
	app.handleLoginChallenge(rec, req)
	return rec.Body.String()
}

func codeFrom(app *App, ip, code string) string {
	req := postForm("/login/code", url.Values{"code": {code}})
	req.RemoteAddr = ip + ":5000"
	rec := httptest.NewRecorder()
	app.handleLoginCode(rec, req)
	return rec.Body.String()
}

// At most one code every 10 s, from any client.
func TestLoginChallengeThrottle(t *testing.T) {
	app, f, clk := throttleApp(t)
	challengeFrom(app, "192.168.1.50")
	*clk = clk.Add(5 * time.Second)
	body := challengeFrom(app, "192.168.1.50")
	*clk = clk.Add(time.Second)
	challengeFrom(app, "192.168.1.51")
	if n := f.challenges.Load(); n != 1 {
		t.Fatalf("Move asked for %d codes within 10 s, want 1", n)
	}
	if !strings.Contains(body, "A code was just shown") || !strings.Contains(body, `name="code"`) {
		t.Errorf("throttled challenge page:\n%s", body)
	}
	*clk = clk.Add(10 * time.Second)
	challengeFrom(app, "192.168.1.50")
	if n := f.challenges.Load(); n != 2 {
		t.Errorf("Move asked for %d codes after 10 s, want 2", n)
	}
}

// Wrong codes from one client: three are free, then 30 s, doubling to 15 min.
// While blocked, nothing reaches Move.
func TestLoginWrongCodeBackoff(t *testing.T) {
	app, f, clk := throttleApp(t)
	ip := "192.168.1.50"
	for i := 0; i < 3; i++ {
		codeFrom(app, ip, "000000")
	}
	before := f.codes.Load()
	body := codeFrom(app, ip, "123456")
	if f.codes.Load() != before {
		t.Fatal("a blocked client's code reached Move")
	}
	if !strings.Contains(body, "Too many wrong codes") {
		t.Errorf("blocked page:\n%s", body)
	}
	wantBlocks := []time.Duration{30 * time.Second, time.Minute, 2 * time.Minute, 4 * time.Minute,
		8 * time.Minute, 15 * time.Minute, 15 * time.Minute}
	for i, block := range wantBlocks {
		*clk = clk.Add(block - time.Second)
		before = f.codes.Load()
		codeFrom(app, ip, "000000")
		if f.codes.Load() != before {
			t.Fatalf("block %d: a code reached Move after %v, block is %v", i, block-time.Second, block)
		}
		*clk = clk.Add(time.Second)
		codeFrom(app, ip, "000000") // allowed, wrong: the next block starts
		if f.codes.Load() != before+1 {
			t.Fatalf("block %d: no code reached Move after %v", i, block)
		}
	}
	// Another client is not blocked by this one.
	before = f.codes.Load()
	codeFrom(app, "192.168.1.60", "000000")
	if f.codes.Load() != before+1 {
		t.Error("another client was blocked")
	}
}

// A right code clears the client's count.
func TestLoginRightCodeClearsBackoff(t *testing.T) {
	app, f, _ := throttleApp(t)
	ip := "192.168.1.50"
	codeFrom(app, ip, "000000")
	codeFrom(app, ip, "000000")
	codeFrom(app, ip, "123456")
	codeFrom(app, ip, "000000")
	codeFrom(app, ip, "000000")
	before := f.codes.Load()
	codeFrom(app, ip, "000000")
	if f.codes.Load() != before+1 {
		t.Error("the count was not cleared by a right code")
	}
}

// At most 30 wrong codes an hour, from all clients together.
func TestLoginGlobalWrongCodeCap(t *testing.T) {
	app, f, clk := throttleApp(t)
	for i := 0; i < 30; i++ {
		codeFrom(app, fmt.Sprintf("10.0.%d.%d", i/200, i%200), "000000")
	}
	before := f.codes.Load()
	body := codeFrom(app, "10.9.9.9", "123456")
	if f.codes.Load() != before {
		t.Fatal("a code reached Move past the hourly cap")
	}
	if !strings.Contains(body, "Too many wrong codes") {
		t.Errorf("capped page:\n%s", body)
	}
	*clk = clk.Add(time.Hour + time.Second)
	codeFrom(app, "10.9.9.9", "123456")
	if f.codes.Load() != before+1 {
		t.Error("the cap did not lift after an hour")
	}
}

// Memory stays bounded however many clients try.
func TestLoginThrottleBounded(t *testing.T) {
	app, _, clk := throttleApp(t)
	for i := 0; i < 5000; i++ {
		ip := fmt.Sprintf("10.%d.%d.%d", i/65536, (i/256)%256, i%256)
		challengeFrom(app, ip)
		codeFrom(app, ip, "000000")
		*clk = clk.Add(time.Second)
	}
	if n := app.auth.throttle.clients(); n > loginThrottleMaxClients {
		t.Errorf("throttle holds %d clients, cap %d", n, loginThrottleMaxClients)
	}
}
