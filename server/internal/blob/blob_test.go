package blob

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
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

func TestPutRangeResumes(t *testing.T) {
	s := newStore(t, 1024)
	data := []byte("the quick brown fox jumps over the lazy dog")
	hash := HashBytes(data)
	total := int64(len(data))

	stored, complete, _, err := s.PutRange("demo", hash, 0, total, bytes.NewReader(data[:10]))
	if err != nil || complete || stored != 10 {
		t.Fatalf("first piece: %d %v %v", stored, complete, err)
	}
	if s.Has("demo", hash) || s.PartialSize("demo", hash) != 10 {
		t.Fatal("partial upload must not be visible as a blob")
	}
	// A piece at the wrong offset is refused and says where to continue.
	if stored, _, _, err := s.PutRange("demo", hash, 20, total, bytes.NewReader(data[20:30])); !errors.Is(err, ErrBadOffset) || stored != 10 {
		t.Fatalf("wrong offset: %d %v", stored, err)
	}
	// An interrupted piece keeps what arrived.
	if stored, _, _, err := s.PutRange("demo", hash, 10, total, io.MultiReader(bytes.NewReader(data[10:15]), errReader{})); err == nil || stored != 15 {
		t.Fatalf("interrupted: %d %v", stored, err)
	}
	stored, complete, created, err := s.PutRange("demo", hash, 15, total, bytes.NewReader(data[15:]))
	if err != nil || !complete || !created || stored != total {
		t.Fatalf("last piece: %d %v %v %v", stored, complete, created, err)
	}
	if got, _ := s.ReadAll("demo", hash); !bytes.Equal(got, data) {
		t.Fatalf("content: %q", got)
	}
	if s.PartialSize("demo", hash) != 0 {
		t.Fatal("partial file left behind")
	}
	// Uploading an existing blob again completes at once.
	if _, complete, created, err := s.PutRange("demo", hash, 0, total, bytes.NewReader(data[:5])); err != nil || !complete || created {
		t.Fatalf("existing: %v %v %v", complete, created, err)
	}
}

func TestPutRangeRejects(t *testing.T) {
	s := newStore(t, 16)
	data := []byte("0123456789")
	hash := HashBytes(data)
	if _, _, _, err := s.PutRange("demo", hash, 0, 17, bytes.NewReader(data)); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("too large: %v", err)
	}
	if _, _, _, err := s.PutRange("demo", hash, 0, 10, bytes.NewReader([]byte("abcdefghij"))); !errors.Is(err, ErrHashMismatch) {
		t.Fatalf("mismatch: %v", err)
	}
	if s.PartialSize("demo", hash) != 0 {
		t.Fatal("a mismatching upload must be discarded")
	}
}

func TestCleanPartials(t *testing.T) {
	s := newStore(t, 1024)
	hash := HashBytes([]byte("0123456789"))
	if _, _, _, err := s.PutRange("demo", hash, 0, 10, strings.NewReader("01234")); err != nil {
		t.Fatal(err)
	}
	if n := s.CleanPartials(time.Hour); n != 0 {
		t.Fatalf("fresh part removed: %d", n)
	}
	if n := s.CleanPartials(-time.Second); n != 1 || s.PartialSize("demo", hash) != 0 {
		t.Fatalf("stale part kept: %d", n)
	}
}

type errReader struct{}

func (errReader) Read([]byte) (int, error) { return 0, errors.New("connection reset") }

func TestHTTPRangeUpload(t *testing.T) {
	s := newStore(t, 1024)
	h := &Handler{Store: s, Auth: fakeAuth{"tok": "demo"}, Logger: slog.New(slog.NewTextHandler(io.Discard, nil))}
	mux := http.NewServeMux()
	h.Register(mux)
	srv := httptest.NewServer(mux)
	defer srv.Close()

	data := []byte("0123456789abcdefghij")
	hash := HashBytes(data)
	put := func(first, last int) *http.Response {
		req, _ := http.NewRequest("PUT", srv.URL+"/blobs/"+hash, bytes.NewReader(data[first:last+1]))
		req.Header.Set("Authorization", "Bearer tok")
		req.Header.Set("Content-Range", fmt.Sprintf("bytes %d-%d/%d", first, last, len(data)))
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		resp.Body.Close()
		return resp
	}
	head := func() *http.Response {
		req, _ := http.NewRequest("HEAD", srv.URL+"/blobs/"+hash, nil)
		req.Header.Set("Authorization", "Bearer tok")
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		resp.Body.Close()
		return resp
	}

	if r := put(0, 7); r.StatusCode != 202 || r.Header.Get(UploadOffsetHeader) != "8" {
		t.Fatalf("first: %d %q", r.StatusCode, r.Header.Get(UploadOffsetHeader))
	}
	if r := head(); r.StatusCode != 404 || r.Header.Get(UploadOffsetHeader) != "8" {
		t.Fatalf("head while partial: %d %q", r.StatusCode, r.Header.Get(UploadOffsetHeader))
	}
	if r := put(12, 19); r.StatusCode != 409 || r.Header.Get(UploadOffsetHeader) != "8" {
		t.Fatalf("gap: %d %q", r.StatusCode, r.Header.Get(UploadOffsetHeader))
	}
	if r := put(8, 19); r.StatusCode != 201 {
		t.Fatalf("last: %d", r.StatusCode)
	}
	if r := head(); r.StatusCode != 200 || r.ContentLength != int64(len(data)) {
		t.Fatalf("head: %d %d", r.StatusCode, r.ContentLength)
	}
	for _, cr := range []string{"bytes 5-2/20", "bytes 0-20/20", "items 0-1/2", "bytes 0-1"} {
		req, _ := http.NewRequest("PUT", srv.URL+"/blobs/"+hash, strings.NewReader("ab"))
		req.Header.Set("Authorization", "Bearer tok")
		req.Header.Set("Content-Range", cr)
		resp, err := http.DefaultClient.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		resp.Body.Close()
		if resp.StatusCode != 400 {
			t.Fatalf("%q: %d", cr, resp.StatusCode)
		}
	}
}

func TestDeleteAndRemoveOlderThan(t *testing.T) {
	s := newStore(t, 1024)
	a, b := HashBytes([]byte("a")), HashBytes([]byte("b"))
	for _, x := range []struct{ h, data string }{{a, "a"}, {b, "b"}} {
		if _, err := s.Put("demo", x.h, strings.NewReader(x.data)); err != nil {
			t.Fatal(err)
		}
	}
	if err := s.Delete("demo", a); err != nil || s.Has("demo", a) {
		t.Fatalf("delete: %v", err)
	}
	if err := s.Delete("demo", a); err != nil {
		t.Fatalf("deleting a missing blob: %v", err)
	}
	if err := s.Delete("demo", "nohash"); !errors.Is(err, ErrInvalidKey) {
		t.Fatalf("invalid key: %v", err)
	}
	if n := s.RemoveOlderThan(time.Hour); n != 0 || !s.Has("demo", b) {
		t.Fatalf("fresh blob removed: %d", n)
	}
	if n := s.RemoveOlderThan(-time.Second); n != 1 || s.Has("demo", b) {
		t.Fatalf("old blob kept: %d", n)
	}
}

func TestHandlerPrefix(t *testing.T) {
	s := newStore(t, 1024)
	h := &Handler{Store: s, Auth: fakeAuth{"good": "demo"}, Logger: slog.New(slog.NewTextHandler(io.Discard, nil)), Prefix: "/packages"}
	mux := http.NewServeMux()
	h.Register(mux)
	srv := httptest.NewServer(mux)
	defer srv.Close()
	hash := HashBytes([]byte("pkg"))
	req, _ := http.NewRequest(http.MethodPut, srv.URL+"/packages/"+hash, strings.NewReader("pkg"))
	req.Header.Set("Authorization", "Bearer good")
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusCreated {
		t.Fatalf("put: %d", resp.StatusCode)
	}
	req, _ = http.NewRequest(http.MethodGet, srv.URL+"/blobs/"+hash, nil)
	req.Header.Set("Authorization", "Bearer good")
	resp, err = http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusNotFound {
		t.Fatalf("/blobs must not be served: %d", resp.StatusCode)
	}
}
