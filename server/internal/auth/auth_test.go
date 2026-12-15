package auth

import (
	"testing"
	"time"
)

func TestPassword(t *testing.T) {
	h, err := HashPassword("secret")
	if err != nil {
		t.Fatal(err)
	}
	if !CheckPassword(h, "secret") || CheckPassword(h, "Secret") {
		t.Fatal("password check wrong")
	}
}

func TestTokenSlidingExpiry(t *testing.T) {
	now := time.Unix(0, 0)
	tok := NewTokens(time.Minute, func() time.Time { return now })
	s, _ := tok.Issue("sess", "u1")

	now = now.Add(50 * time.Second)
	if info, ok := tok.Lookup(s); !ok || info.UserID != "u1" || info.Session != "sess" {
		t.Fatal("token should be valid")
	}
	now = now.Add(50 * time.Second) // 100 s after issue, 50 s after last use
	if _, ok := tok.Lookup(s); !ok {
		t.Fatal("lookup should have extended the token")
	}
	now = now.Add(61 * time.Second)
	if _, ok := tok.Lookup(s); ok {
		t.Fatal("token should have expired")
	}
	if _, ok := tok.Lookup("nope"); ok {
		t.Fatal("unknown token accepted")
	}
}
