package main

import (
	"context"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"nhooyr.io/websocket"
)

// dialRemoteUI opens /ws/remote-ui on a server that presents every
// connection as coming from remote (the test client is on loopback), with
// the given Origin header ("" sends none). It reports whether the upgrade
// was accepted.
func dialRemoteUI(t *testing.T, remote, origin string) bool {
	t.Helper()
	ru := NewRemoteUI(nil, nil, t.TempDir(), slog.New(slog.NewTextHandler(io.Discard, nil)))
	s := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		r.RemoteAddr = remote
		ru.ServeHTTP(w, r)
	}))
	t.Cleanup(s.Close)

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	h := http.Header{}
	if origin != "" {
		h.Set("Origin", strings.ReplaceAll(origin, "HOST", strings.TrimPrefix(s.URL, "http://")))
	}
	conn, resp, err := websocket.Dial(ctx, "ws"+strings.TrimPrefix(s.URL, "http")+"/ws/remote-ui",
		&websocket.DialOptions{HTTPHeader: h})
	if err != nil {
		if resp == nil {
			t.Fatalf("dial: %v", err)
		}
		return false
	}
	conn.Close(websocket.StatusNormalClosure, "")
	return true
}

// From the network the socket takes only this manager's own origin: a page
// on another port of the same host (SameSite ignores the port, so it would
// carry the sign-in cookie) or another host is refused. A client that sends
// no Origin is not a browser and is let through to the sign-in gate.
func TestRemoteUISocketOriginFromNetwork(t *testing.T) {
	for _, c := range []struct {
		origin string
		want   bool
	}{
		{"http://HOST", true},
		{"", true},
		{"http://127.0.0.1:1", false},       // same host, other port
		{"http://evil.example", false},      // another site
		{"http://evil.example:7700", false}, // another host, our port
		{"null", false},                     // sandboxed frame / file://
	} {
		if got := dialRemoteUI(t, lan, c.origin); got != c.want {
			t.Errorf("network, Origin %q: accepted = %v, want %v", c.origin, got, c.want)
		}
	}
}

// On the device (Pung Sync, the shadow UI) any origin is taken, as before.
func TestRemoteUISocketOriginFromDevice(t *testing.T) {
	for _, origin := range []string{"http://HOST", "", "http://127.0.0.1:1", "http://evil.example", "null"} {
		if !dialRemoteUI(t, "127.0.0.1:40000", origin) {
			t.Errorf("device, Origin %q: refused", origin)
		}
	}
}
