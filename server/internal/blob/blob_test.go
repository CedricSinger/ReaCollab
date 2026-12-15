package blob

import (
	"bytes"
	"errors"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

func newStore(t *testing.T, max int64) *Store {
	t.Helper()
	s, err := New(t.TempDir(), max)
	if err != nil {
		t.Fatal(err)
	}
	return s
}

func TestPutVerifyAndRead(t *testing.T) {
	s := newStore(t, 1024)
	data := []byte("hello chunk")
	hash := HashBytes(data)

	created, err := s.Put("demo", hash, bytes.NewReader(data))
	if err != nil || !created {
		t.Fatalf("put: %v %v", created, err)
	}
	if created, err := s.Put("demo", hash, bytes.NewReader(data)); err != nil || created {
		t.Fatalf("second put: %v %v", created, err)
	}
	got, err := s.ReadAll("demo", hash)
	if err != nil || !bytes.Equal(got, data) {
		t.Fatalf("read: %q %v", got, err)
	}
	if s.Has("other", hash) {
		t.Fatal("blobs must be partitioned by session")
	}
	if m := s.Missing("demo", []string{hash, HashBytes([]byte("x"))}); len(m) != 1 {
		t.Fatalf("missing = %v", m)
	}
}

func TestPutRejects(t *testing.T) {
	s := newStore(t, 8)
	if _, err := s.Put("demo", HashBytes([]byte("abc")), strings.NewReader("abd")); !errors.Is(err, ErrHashMismatch) {
		t.Fatalf("mismatch: %v", err)
	}
	big := []byte("123456789")
	if _, err := s.Put("demo", HashBytes(big), bytes.NewReader(big)); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("too large: %v", err)
	}
	if _, err := s.Put("../x", HashBytes(big), bytes.NewReader(big)); !errors.Is(err, ErrInvalidKey) {
		t.Fatalf("bad session: %v", err)
	}
	if _, err := s.Put("demo", "ABC", bytes.NewReader(big)); !errors.Is(err, ErrInvalidKey) {
		t.Fatalf("bad hash: %v", err)
	}
}

type fakeAuth map[string]string

func (f fakeAuth) SessionForToken(t string) (string, bool) { s, ok := f[t]; return s, ok }

func TestHTTP(t *testing.T) {
	s := newStore(t, 1024)
	h := &Handler{Store: s, Auth: fakeAuth{"tok": "demo"}, Logger: slog.New(slog.NewTextHandler(io.Discard, nil))}
	mux := http.NewServeMux()
	h.Register(mux)
	srv := httptest.NewServer(mux)
	defer srv.Close()

	data := []byte("0123456789")
	hash := HashBytes(data)
	do := func(method, token, path string, body []byte, hdr map[string]string) *http.Response {
		req, _ := http.NewRequest(method, srv.URL+path, bytes.NewReader(body))
		if token != "" {
			req.Header.Set("Authorization", "Bearer "+token)
		}
		for k, v := range hdr {
			req.Header.Set(k, v)
		}
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { resp.Body.Close() })
		return resp
	}

	if r := do("PUT", "", "/blobs/"+hash, data, nil); r.StatusCode != 401 {
		t.Fatalf("no token: %d", r.StatusCode)
	}
	if r := do("PUT", "tok", "/blobs/"+hash, []byte("wrong"), nil); r.StatusCode != 422 {
		t.Fatalf("mismatch: %d", r.StatusCode)
	}
	if r := do("PUT", "tok", "/blobs/"+hash, data, nil); r.StatusCode != 201 {
		t.Fatalf("put: %d", r.StatusCode)
	}
	if r := do("PUT", "tok", "/blobs/"+hash, data, nil); r.StatusCode != 200 {
		t.Fatalf("re-put: %d", r.StatusCode)
	}
	if r := do("HEAD", "tok", "/blobs/"+hash, nil, nil); r.StatusCode != 200 || r.ContentLength != 10 {
		t.Fatalf("head: %d %d", r.StatusCode, r.ContentLength)
	}
	r := do("GET", "tok", "/blobs/"+hash, nil, map[string]string{"Range": "bytes=4-"})
	body, _ := io.ReadAll(r.Body)
	if r.StatusCode != 206 || string(body) != "456789" {
		t.Fatalf("range: %d %q", r.StatusCode, body)
	}
	if r := do("GET", "tok", "/blobs/"+HashBytes([]byte("nope")), nil, nil); r.StatusCode != 404 {
		t.Fatalf("missing: %d", r.StatusCode)
	}
}
