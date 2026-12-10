// schwung-manager/move_auth.go
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"strconv"
	"strings"
	"time"
)

// moveTokenCookie is Move Manager's sign-in cookie, and the header name its
// API also accepts. Measured on Move 2.2.0b1: Max-Age 30 days, HttpOnly,
// SameSite=Strict, no Domain.
const moveTokenCookie = "Ableton-Challenge-Response-Token"

type moveAuthStatus int

const (
	moveAuthValid moveAuthStatus = iota
	moveAuthInvalid
	moveAuthUnavailable // Move did not answer 200 or 401
)

// MoveAuthClient talks to Move Manager's sign-in API on this device.
type MoveAuthClient struct {
	BaseURL string // "http://127.0.0.1" on the device
	HTTP    *http.Client
}

func NewMoveAuthClient(baseURL string) *MoveAuthClient {
	return &MoveAuthClient{
		BaseURL: strings.TrimRight(baseURL, "/"),
		HTTP:    &http.Client{Timeout: 3 * time.Second},
	}
}

// Check asks Move whether token is signed in, with the cheapest read-only
// call that needs a token.
func (c *MoveAuthClient) Check(ctx context.Context, token string) moveAuthStatus {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, c.BaseURL+"/api/v1/system/version", nil)
	if err != nil {
		return moveAuthUnavailable
	}
	req.Header.Set(moveTokenCookie, token)
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return moveAuthUnavailable
	}
	defer resp.Body.Close()
	io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
	switch resp.StatusCode {
	case http.StatusOK:
		return moveAuthValid
	case http.StatusUnauthorized:
		return moveAuthInvalid
	}
	return moveAuthUnavailable
}

// RequestCode asks Move to show a sign-in code on its screen.
func (c *MoveAuthClient) RequestCode(ctx context.Context) error {
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, c.BaseURL+"/api/v1/challenge", nil)
	if err != nil {
		return err
	}
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("move challenge: status %d", resp.StatusCode)
	}
	return nil
}

// codeResult is what Move said about a submitted code.
type codeResult struct {
	Token       string
	Cookie      *http.Cookie // Move's own Set-Cookie for the token, if it sent one
	Wrong       bool         // Move refused the code
	RetriesLeft int          // from X-Retries-Left; -1 when Move did not say
}

// SubmitCode sends the code the user typed. A wrong code is not an error;
// an answer we do not recognise is.
func (c *MoveAuthClient) SubmitCode(ctx context.Context, code string) (codeResult, error) {
	res := codeResult{RetriesLeft: -1}
	body, _ := json.Marshal(map[string]string{"secret": code})
	req, err := http.NewRequestWithContext(ctx, http.MethodPost,
		c.BaseURL+"/api/v1/challenge-response", bytes.NewReader(body))
	if err != nil {
		return res, err
	}
	req.Header.Set("Content-Type", "application/json")
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return res, err
	}
	defer resp.Body.Close()
	if n, err := strconv.Atoi(resp.Header.Get("X-Retries-Left")); err == nil {
		res.RetriesLeft = n
	}
	switch resp.StatusCode {
	case http.StatusOK:
		var out struct {
			Token string `json:"token"`
		}
		if err := json.NewDecoder(io.LimitReader(resp.Body, 4096)).Decode(&out); err != nil || out.Token == "" {
			return res, fmt.Errorf("move challenge-response: no token in answer")
		}
		res.Token = out.Token
		for _, ck := range resp.Cookies() {
			if ck.Name == moveTokenCookie {
				res.Cookie = ck
			}
		}
		return res, nil
	case http.StatusBadRequest, http.StatusUnauthorized, http.StatusForbidden:
		res.Wrong = true
		return res, nil
	}
	return res, fmt.Errorf("move challenge-response: status %d", resp.StatusCode)
}
