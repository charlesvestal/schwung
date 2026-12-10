// schwung-manager/auth_cache.go
package main

import (
	"crypto/sha256"
	"sync"
	"time"
)

// tokenCache remembers tokens Move confirmed, so not every request costs a
// call to Move. Keys are SHA-256 of the token. When full, expired entries
// are dropped first; if it is still full, it is cleared, which only costs
// some extra checks with Move.
type tokenCache struct {
	mu  sync.Mutex
	ttl time.Duration
	max int
	now func() time.Time
	m   map[[32]byte]time.Time // token hash -> expiry
}

func newTokenCache(ttl time.Duration, max int, now func() time.Time) *tokenCache {
	return &tokenCache{ttl: ttl, max: max, now: now, m: make(map[[32]byte]time.Time)}
}

func (c *tokenCache) valid(token string) bool {
	key := sha256.Sum256([]byte(token))
	c.mu.Lock()
	defer c.mu.Unlock()
	exp, ok := c.m[key]
	if !ok {
		return false
	}
	if c.now().Before(exp) {
		return true
	}
	delete(c.m, key)
	return false
}

func (c *tokenCache) remember(token string) {
	key := sha256.Sum256([]byte(token))
	c.mu.Lock()
	defer c.mu.Unlock()
	if _, ok := c.m[key]; !ok && len(c.m) >= c.max {
		now := c.now()
		for k, exp := range c.m {
			if !now.Before(exp) {
				delete(c.m, k)
			}
		}
		if len(c.m) >= c.max {
			c.m = make(map[[32]byte]time.Time)
		}
	}
	c.m[key] = c.now().Add(c.ttl)
}

func (c *tokenCache) forget(token string) {
	key := sha256.Sum256([]byte(token))
	c.mu.Lock()
	defer c.mu.Unlock()
	delete(c.m, key)
}

func (c *tokenCache) size() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.m)
}
