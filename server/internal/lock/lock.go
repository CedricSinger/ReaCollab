// Package lock implements the authoritative per-session lock table.
//
// Locks are owned by user IDs. A lock may carry a TTL (implicit locks on
// global objects); it then expires unless renewed. Requests are served
// first-come-first-served; the table is safe for concurrent use.
package lock

import (
	"sort"
	"sync"
	"time"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

type entry struct {
	obj     protocol.ObjectRef
	holder  string
	ttl     time.Duration // 0 = no expiry
	expires time.Time
}

// Table is a lock table. The zero value is not usable; use New.
type Table struct {
	mu    sync.Mutex
	locks map[string]*entry
	now   func() time.Time
}

// New returns an empty table. now may be nil (time.Now).
func New(now func() time.Time) *Table {
	if now == nil {
		now = time.Now
	}
	return &Table{locks: map[string]*entry{}, now: now}
}

// Acquire requests locks for holder. Objects already held by holder are
// granted again (their TTL is reset to ttl). With atomic, nothing is granted
// unless everything can be.
func (t *Table) Acquire(holder string, objs []protocol.ObjectRef, ttl time.Duration, atomic bool) (granted []protocol.ObjectRef, denied []protocol.LockInfo) {
	t.mu.Lock()
	defer t.mu.Unlock()
	now := t.now()
	t.expireLocked(now)

	for _, o := range dedupe(objs) {
		if e, ok := t.locks[o.Key()]; ok && e.holder != holder {
			denied = append(denied, protocol.LockInfo{Object: o, Holder: e.holder})
		} else {
			granted = append(granted, o)
		}
	}
	if atomic && len(denied) > 0 {
		return nil, denied
	}
	for _, o := range granted {
		e := &entry{obj: o, holder: holder, ttl: ttl}
		if ttl > 0 {
			e.expires = now.Add(ttl)
		}
		t.locks[o.Key()] = e
	}
	return granted, denied
}

// Release frees the given locks if held by holder and returns the released ones.
func (t *Table) Release(holder string, objs []protocol.ObjectRef) []protocol.ObjectRef {
	t.mu.Lock()
	defer t.mu.Unlock()
	var out []protocol.ObjectRef
	for _, o := range dedupe(objs) {
		if e, ok := t.locks[o.Key()]; ok && e.holder == holder {
			delete(t.locks, o.Key())
			out = append(out, o)
		}
	}
	return out
}

// ReleaseAll frees every lock of holder.
func (t *Table) ReleaseAll(holder string) []protocol.ObjectRef {
	t.mu.Lock()
	defer t.mu.Unlock()
	var out []protocol.ObjectRef
	for k, e := range t.locks {
		if e.holder == holder {
			delete(t.locks, k)
			out = append(out, e.obj)
		}
	}
	sortRefs(out)
	return out
}

// HeldBy reports whether holder currently holds obj (expired locks do not count).
func (t *Table) HeldBy(holder string, obj protocol.ObjectRef) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	e, ok := t.locks[obj.Key()]
	return ok && e.holder == holder && (e.ttl == 0 || t.now().Before(e.expires))
}

// Holder returns the current holder of obj.
func (t *Table) Holder(obj protocol.ObjectRef) (string, bool) {
	t.mu.Lock()
	defer t.mu.Unlock()
	e, ok := t.locks[obj.Key()]
	if !ok || (e.ttl > 0 && !t.now().Before(e.expires)) {
		return "", false
	}
	return e.holder, true
}

// Renew extends the TTL of obj's lock if held by holder (no-op for locks without TTL).
func (t *Table) Renew(holder string, obj protocol.ObjectRef) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if e, ok := t.locks[obj.Key()]; ok && e.holder == holder && e.ttl > 0 {
		e.expires = t.now().Add(e.ttl)
	}
}

// Expire removes expired locks and returns them.
func (t *Table) Expire() []protocol.LockInfo {
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.expireLocked(t.now())
}

func (t *Table) expireLocked(now time.Time) []protocol.LockInfo {
	var out []protocol.LockInfo
	for k, e := range t.locks {
		if e.ttl > 0 && !now.Before(e.expires) {
			delete(t.locks, k)
			out = append(out, protocol.LockInfo{Object: e.obj, Holder: e.holder})
		}
	}
	return out
}

// Snapshot returns all current locks, sorted by object key.
func (t *Table) Snapshot() []protocol.LockInfo {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.expireLocked(t.now())
	out := make([]protocol.LockInfo, 0, len(t.locks))
	for _, e := range t.locks {
		out = append(out, protocol.LockInfo{Object: e.obj, Holder: e.holder})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Object.Key() < out[j].Object.Key() })
	return out
}

func dedupe(objs []protocol.ObjectRef) []protocol.ObjectRef {
	seen := make(map[string]bool, len(objs))
	out := make([]protocol.ObjectRef, 0, len(objs))
	for _, o := range objs {
		if !seen[o.Key()] {
			seen[o.Key()] = true
			out = append(out, o)
		}
	}
	return out
}

func sortRefs(r []protocol.ObjectRef) {
	sort.Slice(r, func(i, j int) bool { return r[i].Key() < r[j].Key() })
}
