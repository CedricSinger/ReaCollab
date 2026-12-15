// Package blob is a content-addressed file store (SHA-256), partitioned by session.
//
// Layout: <root>/<session>/<hash[0:2]>/<hash>. Uploads are written to a temp
// file, verified and then renamed into place, so readers never see partial blobs.
package blob

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

var (
	ErrHashMismatch = errors.New("blob content does not match its hash")
	ErrTooLarge     = errors.New("blob exceeds the maximum size")
	ErrInvalidKey   = errors.New("invalid session or hash")
	ErrNotFound     = errors.New("blob not found")
)

// Store is a blob store rooted at a directory.
type Store struct {
	root    string
	tmp     string
	maxSize int64
}

// New creates the store directories.
func New(root string, maxSize int64) (*Store, error) {
	s := &Store{root: root, tmp: filepath.Join(root, ".tmp"), maxSize: maxSize}
	if err := os.MkdirAll(s.tmp, 0o750); err != nil {
		return nil, err
	}
	return s, nil
}

// MaxSize returns the size limit for a single blob.
func (s *Store) MaxSize() int64 { return s.maxSize }

func (s *Store) path(session, hash string) (string, error) {
	if !protocol.ValidSessionName(session) || !protocol.ValidHash(hash) {
		return "", ErrInvalidKey
	}
	return filepath.Join(s.root, session, hash[:2], hash), nil
}

// Has reports whether the blob exists.
func (s *Store) Has(session, hash string) bool {
	p, err := s.path(session, hash)
	if err != nil {
		return false
	}
	st, err := os.Stat(p)
	return err == nil && st.Mode().IsRegular()
}

// Missing returns the hashes that are not stored.
func (s *Store) Missing(session string, hashes []string) []string {
	var out []string
	for _, h := range hashes {
		if !s.Has(session, h) {
			out = append(out, h)
		}
	}
	return out
}

// Open opens a blob for reading.
func (s *Store) Open(session, hash string) (*os.File, error) {
	p, err := s.path(session, hash)
	if err != nil {
		return nil, err
	}
	f, err := os.Open(p)
	if errors.Is(err, os.ErrNotExist) {
		return nil, ErrNotFound
	}
	return f, err
}

// ReadAll reads a whole blob into memory (for small state blobs).
func (s *Store) ReadAll(session, hash string) ([]byte, error) {
	f, err := s.Open(session, hash)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return io.ReadAll(f)
}

// Put stores r under hash after verifying it. Returns created=false if the
// blob already existed (the content is then not read).
func (s *Store) Put(session, hash string, r io.Reader) (created bool, err error) {
	dst, err := s.path(session, hash)
	if err != nil {
		return false, err
	}
	if s.Has(session, hash) {
		return false, nil
	}

	tmp, err := os.CreateTemp(s.tmp, "upload-*")
	if err != nil {
		return false, err
	}
	defer func() {
		if tmp != nil {
			tmp.Close()
			os.Remove(tmp.Name())
		}
	}()

	h := sha256.New()
	n, err := io.Copy(io.MultiWriter(tmp, h), io.LimitReader(r, s.maxSize+1))
	if err != nil {
		return false, err
	}
	if n > s.maxSize {
		return false, ErrTooLarge
	}
	if got := hex.EncodeToString(h.Sum(nil)); got != hash {
		return false, fmt.Errorf("%w (got %s)", ErrHashMismatch, got)
	}
	if err := tmp.Sync(); err != nil {
		return false, err
	}
	if err := tmp.Close(); err != nil {
		return false, err
	}
	if err := os.MkdirAll(filepath.Dir(dst), 0o750); err != nil {
		return false, err
	}
	if err := os.Rename(tmp.Name(), dst); err != nil {
		if s.Has(session, hash) { // concurrent upload of the same blob won
			return false, nil
		}
		return false, err
	}
	tmp = nil
	return true, nil
}

// HashBytes returns the lowercase hex SHA-256 of b.
func HashBytes(b []byte) string {
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}
