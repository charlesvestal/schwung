package main

import (
	"fmt"
	"testing"
	"time"
)

type fakeClock struct{ t time.Time }

func (c *fakeClock) now() time.Time          { return c.t }
func (c *fakeClock) advance(d time.Duration) { c.t = c.t.Add(d) }

func TestTokenCacheExpires(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1_000_000, 0)}
	c := newTokenCache(5*time.Minute, 10, clk.now)
	c.remember("tok")
	if !c.valid("tok") {
		t.Fatal("just remembered: want valid")
	}
	clk.advance(4*time.Minute + 59*time.Second)
	if !c.valid("tok") {
		t.Error("before 5 minutes: want valid")
	}
	clk.advance(2 * time.Second)
	if c.valid("tok") {
		t.Error("after 5 minutes: want invalid")
	}
}

func TestTokenCacheForget(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1_000_000, 0)}
	c := newTokenCache(5*time.Minute, 10, clk.now)
	c.remember("tok")
	c.forget("tok")
	if c.valid("tok") {
		t.Error("forgotten token still valid")
	}
}

func TestTokenCacheCap(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1_000_000, 0)}
	c := newTokenCache(5*time.Minute, 10, clk.now)
	for i := 0; i < 100; i++ {
		c.remember(fmt.Sprintf("tok-%d", i))
		if n := c.size(); n > 10 {
			t.Fatalf("size %d after %d inserts, cap is 10", n, i+1)
		}
	}
	if !c.valid("tok-99") {
		t.Error("the newest token must survive the cap")
	}
}

func TestTokenCacheDoesNotStoreTokens(t *testing.T) {
	c := newTokenCache(5*time.Minute, 10, time.Now)
	c.remember("secret-token-value")
	for k := range c.m {
		if string(k[:]) == "secret-token-value" {
			t.Fatal("token stored in the clear")
		}
	}
}
