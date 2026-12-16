// Package blob is a content-addressed file store (SHA-256), partitioned by session.
//
// Layout: <root>/<session>/<hash[0:2]>/<hash>. Uploads are written to a temp
// file, verified and then renamed into place, so readers never see partial blobs.
// Large blobs (media) can be uploaded in ranges; the unfinished part is kept in
// <root>/.partial/<session>/<hash> so an interrupted upload can be resumed.
package blob

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sync"
	"time"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

var (
	ErrHashMismatch = errors.New("blob content does not match its hash")
	ErrTooLarge     = errors.New("blob exceeds the maximum size")
	ErrInvalidKey   = errors.New("invalid session or hash")
	ErrNotFound     = errors.New("blob not found")
	ErrBadOffset    = errors.New("upload offset does not match the stored part")
)

// Store is a blob store rooted at a directory.
type Store struct {
	root    string
	tmp     string
	partial string
	maxSize int64

	mu    sync.Mutex
	locks map[string]*sync.Mutex // per partial upload
}

// New creates the store directories.
func New(root string, maxSize int64) (*Store, error) {
	s := &Store{
		root:    root,
		tmp:     filepath.Join(root, ".tmp"),
		partial: filepath.Join(root, ".partial"),
		maxSize: maxSize,
		locks:   map[string]*sync.Mutex{},
	}
	for _, d := range []string{s.tmp, s.partial} {
		if err := os.MkdirAll(d, 0o750); err != nil {
			return nil, err
		}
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

func (s *Store) partialPath(session, hash string) (string, error) {
	if !protocol.ValidSessionName(session) || !protocol.ValidHash(hash) {
		return "", ErrInvalidKey
	}
	return filepath.Join(s.partial, session, hash), nil
}

// lockPartial serializes range uploads of the same blob.
func (s *Store) lockPartial(key string) func() {
	s.mu.Lock()
	l, ok := s.locks[key]
	if !ok {
		l = &sync.Mutex{}
		s.locks[key] = l
	}
	s.mu.Unlock()
	l.Lock()
	return l.Unlock
}

// PartialSize returns how many bytes of an unfinished range upload are stored.
func (s *Store) PartialSize(session, hash string) int64 {
	p, err := s.partialPath(session, hash)
	if err != nil {
		return 0
	}
	st, err := os.Stat(p)
	if err != nil {
		return 0
	}
	return st.Size()
}

// PutRange stores the bytes [offset, offset+len) of a blob of the given total size.
// offset must equal the size stored so far (ErrBadOffset otherwise; stored tells
// where to continue). When the last byte arrives the blob is verified and moved
// into place (complete=true). If the blob exists already, nothing is read and
// complete is true.
func (s *Store) PutRange(session, hash string, offset, total int64, r io.Reader) (stored int64, complete, created bool, err error) {
	dst, err := s.path(session, hash)
	if err != nil {
		return 0, false, false, err
	}
	pp, _ := s.partialPath(session, hash)
	if total > s.maxSize || total < 0 {
		return 0, false, false, ErrTooLarge
	}
	unlock := s.lockPartial(pp)
	defer unlock()
	if s.Has(session, hash) {
		os.Remove(pp)
		return total, true, false, nil
	}

	cur := s.PartialSize(session, hash)
	if offset != cur {
		return cur, false, false, ErrBadOffset
	}
	if err := os.MkdirAll(filepath.Dir(pp), 0o750); err != nil {
		return cur, false, false, err
	}
	f, err := os.OpenFile(pp, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o640)
	if err != nil {
		return cur, false, false, err
	}
	n, err := io.Copy(f, io.LimitReader(r, total-cur))
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	stored = cur + n
	if err != nil {
		return stored, false, false, err
	}
	if stored < total {
		return stored, false, false, nil
	}

	// Complete: verify and move into place.
	got, err := hashFile(pp)
	if err != nil {
		return stored, false, false, err
	}
	if got != hash {
		os.Remove(pp)
		return 0, false, false, fmt.Errorf("%w (got %s)", ErrHashMismatch, got)
	}
	if err := os.MkdirAll(filepath.Dir(dst), 0o750); err != nil {
		return stored, false, false, err
	}
	if err := os.Rename(pp, dst); err != nil {
		if s.Has(session, hash) {
			os.Remove(pp)
			return total, true, false, nil
		}
		return stored, false, false, err
	}
	return total, true, true, nil
}

// CleanPartials removes unfinished uploads that were not continued for maxAge.
func (s *Store) CleanPartials(maxAge time.Duration) (removed int) {
	cutoff := time.Now().Add(-maxAge)
	sessions, _ := os.ReadDir(s.partial)
	for _, sd := range sessions {
		dir := filepath.Join(s.partial, sd.Name())
		files, _ := os.ReadDir(dir)
		for _, f := range files {
			if info, err := f.Info(); err == nil && info.ModTime().Before(cutoff) {
				p := filepath.Join(dir, f.Name())
				unlock := s.lockPartial(p)
				if os.Remove(p) == nil {
					removed++
				}
				unlock()
				s.mu.Lock()
				delete(s.locks, p)
				s.mu.Unlock()
			}
		}
	}
	return removed
}

// Delete removes a blob and any unfinished upload of it. Deleting a missing blob is not an error.
func (s *Store) Delete(session, hash string) error {
	p, err := s.path(session, hash)
	if err != nil {
		return err
	}
	pp, _ := s.partialPath(session, hash)
	unlock := s.lockPartial(pp)
	defer unlock()
	os.Remove(pp)
	if err := os.Remove(p); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return nil
}

// RemoveOlderThan deletes every blob stored longer than maxAge ago (plugin
// packages). It also works after a restart, as it goes by the files' times.
func (s *Store) RemoveOlderThan(maxAge time.Duration) (removed int) {
	cutoff := time.Now().Add(-maxAge)
	sessions, _ := os.ReadDir(s.root)
	for _, sd := range sessions {
		if !sd.IsDir() || !protocol.ValidSessionName(sd.Name()) {
			continue // .tmp, .partial
		}
		prefixes, _ := os.ReadDir(filepath.Join(s.root, sd.Name()))
		for _, pd := range prefixes {
			dir := filepath.Join(s.root, sd.Name(), pd.Name())
			files, _ := os.ReadDir(dir)
			for _, f := range files {
				if info, err := f.Info(); err == nil && info.Mode().IsRegular() && info.ModTime().Before(cutoff) {
					if os.Remove(filepath.Join(dir, f.Name())) == nil {
						removed++
					}
				}
			}
		}
	}
	return removed + s.CleanPartials(maxAge)
}

func hashFile(p string) (string, error) {
	f, err := os.Open(p)
	if err != nil {
		return "", err
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

// HashBytes returns the lowercase hex SHA-256 of b.
func HashBytes(b []byte) string {
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}
