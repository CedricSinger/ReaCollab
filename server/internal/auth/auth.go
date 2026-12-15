// Package auth handles session passwords (bcrypt) and short-lived bearer tokens.
package auth

import (
	"crypto/rand"
	"crypto/subtle"
	"encoding/base64"
	"sync"
	"time"

	"golang.org/x/crypto/bcrypt"
)

// HashPassword returns a bcrypt hash of password.
func HashPassword(password string) (string, error) {
	h, err := bcrypt.GenerateFromPassword([]byte(password), bcrypt.DefaultCost)
	return string(h), err
}

// CheckPassword reports whether password matches hash.
func CheckPassword(hash, password string) bool {
	return bcrypt.CompareHashAndPassword([]byte(hash), []byte(password)) == nil
}

// ConstantTimeEqual compares two secrets without leaking timing.
func ConstantTimeEqual(a, b string) bool {
	return subtle.ConstantTimeCompare([]byte(a), []byte(b)) == 1
}

// TokenInfo is what a token grants.
type TokenInfo struct {
	Session string
	UserID  string
	Expires time.Time
}

// Tokens is an in-memory token store with sliding expiry: every successful
// lookup extends the token's lifetime by TTL. Tokens do not survive a server
// restart; clients then authenticate again with the session password.
type Tokens struct {
	mu     sync.Mutex
	ttl    time.Duration
	now    func() time.Time
	tokens map[string]*TokenInfo
}

// NewTokens creates a token store. now may be nil (time.Now).
func NewTokens(ttl time.Duration, now func() time.Time) *Tokens {
	if now == nil {
		now = time.Now
	}
	return &Tokens{ttl: ttl, now: now, tokens: map[string]*TokenInfo{}}
}

// Issue creates a new token.
func (t *Tokens) Issue(session, userID string) (string, time.Time) {
	b := make([]byte, 32)
	if _, err := rand.Read(b); err != nil {
		panic(err) // crypto/rand never fails on supported platforms
	}
	tok := base64.RawURLEncoding.EncodeToString(b)
	t.mu.Lock()
	defer t.mu.Unlock()
	exp := t.now().Add(t.ttl)
	t.tokens[tok] = &TokenInfo{Session: session, UserID: userID, Expires: exp}
	return tok, exp
}

// Lookup validates a token and extends its expiry.
func (t *Tokens) Lookup(tok string) (TokenInfo, bool) {
	t.mu.Lock()
	defer t.mu.Unlock()
	info, ok := t.tokens[tok]
	if !ok {
		return TokenInfo{}, false
	}
	now := t.now()
	if !now.Before(info.Expires) {
		delete(t.tokens, tok)
		return TokenInfo{}, false
	}
	info.Expires = now.Add(t.ttl)
	return *info, true
}

// SessionForToken implements blob.Authenticator.
func (t *Tokens) SessionForToken(tok string) (string, bool) {
	info, ok := t.Lookup(tok)
	return info.Session, ok
}

// Sweep removes expired tokens.
func (t *Tokens) Sweep() {
	t.mu.Lock()
	defer t.mu.Unlock()
	now := t.now()
	for k, v := range t.tokens {
		if !now.Before(v.Expires) {
			delete(t.tokens, k)
		}
	}
}
