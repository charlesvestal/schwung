// schwung-manager/auth_throttle.go
package main

import (
	"net"
	"net/http"
	"sync"
	"time"
)

const (
	challengeInterval       = 10 * time.Second // least time between two codes, from anyone
	freeWrongCodes          = 3                // wrong codes a client may enter before a wait
	firstWrongCodeBlock     = 30 * time.Second
	maxWrongCodeBlock       = 15 * time.Minute
	globalWrongCodesPerHour = 30
	loginThrottleMaxClients = 256 // per-client entries kept, so memory stays bounded
)

// loginThrottle limits sign-in attempts in the manager itself, so the number
// of guesses does not depend only on what Move allows.
type loginThrottle struct {
	mu            sync.Mutex
	lastChallenge time.Time
	byIP          map[string]*clientAttempts
	wrongTimes    []time.Time // wrong codes in the last hour, from anyone; at most the cap
}

type clientAttempts struct {
	lastChallenge time.Time
	wrong         int // wrong codes since the last right one
	blockedUntil  time.Time
	nextBlock     time.Duration
	seen          time.Time
}

func newLoginThrottle() *loginThrottle {
	return &loginThrottle{byIP: map[string]*clientAttempts{}}
}

// client returns the entry for ip, making room if needed. Entries not seen
// for an hour and not blocked go first; if it is still full, it is cleared
// (the global cap on wrong codes still holds).
func (t *loginThrottle) client(ip string, now time.Time) *clientAttempts {
	if c := t.byIP[ip]; c != nil {
		c.seen = now
		return c
	}
	if len(t.byIP) >= loginThrottleMaxClients {
		for k, c := range t.byIP {
			if now.Sub(c.seen) > time.Hour || (now.After(c.blockedUntil) && now.Sub(c.lastChallenge) >= challengeInterval) {
				delete(t.byIP, k)
			}
		}
		if len(t.byIP) >= loginThrottleMaxClients {
			t.byIP = map[string]*clientAttempts{}
		}
	}
	c := &clientAttempts{nextBlock: firstWrongCodeBlock, seen: now}
	t.byIP[ip] = c
	return c
}

// allowChallenge reports whether a code may be asked for now, and if so
// counts it.
func (t *loginThrottle) allowChallenge(ip string, now time.Time) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	if !t.lastChallenge.IsZero() && now.Sub(t.lastChallenge) < challengeInterval {
		return false
	}
	c := t.client(ip, now)
	if !c.lastChallenge.IsZero() && now.Sub(c.lastChallenge) < challengeInterval {
		return false
	}
	t.lastChallenge, c.lastChallenge = now, now
	return true
}

func (t *loginThrottle) pruneWrong(now time.Time) {
	i := 0
	for i < len(t.wrongTimes) && now.Sub(t.wrongTimes[i]) >= time.Hour {
		i++
	}
	t.wrongTimes = t.wrongTimes[i:]
}

// allowCode reports whether a code from ip may go to Move now. global is
// true when the hourly cap for everyone is what refused it.
func (t *loginThrottle) allowCode(ip string, now time.Time) (ok, global bool) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.pruneWrong(now)
	if len(t.wrongTimes) >= globalWrongCodesPerHour {
		return false, true
	}
	if c := t.byIP[ip]; c != nil && now.Before(c.blockedUntil) {
		return false, false
	}
	return true, false
}

// wrongCode counts a code Move refused. From the third on, each one blocks
// the client for twice as long as the last, up to maxWrongCodeBlock.
func (t *loginThrottle) wrongCode(ip string, now time.Time) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.pruneWrong(now)
	if len(t.wrongTimes) < globalWrongCodesPerHour {
		t.wrongTimes = append(t.wrongTimes, now)
	}
	c := t.client(ip, now)
	c.wrong++
	if c.wrong >= freeWrongCodes {
		c.blockedUntil = now.Add(c.nextBlock)
		c.nextBlock = min(2*c.nextBlock, maxWrongCodeBlock)
	}
}

// rightCode clears the client's count.
func (t *loginThrottle) rightCode(ip string) {
	t.mu.Lock()
	defer t.mu.Unlock()
	delete(t.byIP, ip)
}

func (t *loginThrottle) clients() int {
	t.mu.Lock()
	defer t.mu.Unlock()
	return len(t.byIP)
}

// clientIP is the connection's address; forwarded headers are ignored, as in
// isLocalRequest.
func clientIP(r *http.Request) string {
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		return r.RemoteAddr
	}
	return host
}
