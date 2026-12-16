package session

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/CedricSinger/ReaCollab/server/internal/blob"
	"github.com/CedricSinger/ReaCollab/server/internal/lock"
	"github.com/CedricSinger/ReaCollab/server/internal/oplog"
	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

type member struct {
	user     oplog.User
	client   *Client // nil while disconnected
	lastSeen time.Time
	presence *protocol.Presence
}

// Session is the live state of one collaboration session. All message
// handling for a session is serialized by mu, which gives every client the
// same order of acks, broadcasts and lock changes.
type Session struct {
	name      string
	m         *Manager
	locks     *lock.Table
	mu        sync.Mutex
	members   map[string]*member                // by user id
	manifests map[string]*protocol.UserManifest // by user id; in memory, sent again on every connect
	requests  map[string]*pluginRequest         // open plugin requests by request id
}

// Name returns the session name.
func (s *Session) Name() string { return s.name }

func (s *Session) attach(ctx context.Context, c *Client, u oplog.User, token string, exp time.Time, reqID string) error {
	s.mu.Lock()
	defer s.mu.Unlock()

	mem, ok := s.members[u.ID]
	if !ok {
		mem = &member{}
		s.members[u.ID] = mem
	}
	mem.user = u
	wasOnline := mem.client != nil
	if wasOnline {
		mem.client.Close("replaced by a new connection")
	}
	mem.client = c
	mem.lastSeen = s.m.opts.Now()

	sess, err := s.m.store.GetSession(ctx, s.name)
	if err != nil {
		return err
	}
	users, err := s.usersLocked(ctx)
	if err != nil {
		return err
	}
	s.sendLocked(c, protocol.Welcome{
		Envelope:      env(protocol.TypeWelcome, reqID),
		Session:       s.name,
		UserID:        u.ID,
		Token:         token,
		TokenExpires:  exp.UTC(),
		Seq:           sess.Seq,
		Users:         users,
		Locks:         s.locks.Snapshot(),
		ServerVersion: s.m.opts.ServerVersion,
		Manifests:     s.manifestsLocked(),
	})
	if !wasOnline {
		s.broadcastLocked(c, protocol.UserEvent{Envelope: env(protocol.TypeUserJoined, ""), User: s.userLocked(mem)})
	}
	return nil
}

// Leave detaches c (connection closed). Its locks are kept until the
// heartbeat timeout so that a quick reconnect does not lose them.
func (s *Session) Leave(c *Client) {
	s.mu.Lock()
	defer s.mu.Unlock()
	mem, ok := s.members[c.UserID]
	if !ok || mem.client != c {
		return // already replaced by a newer connection
	}
	mem.client = nil
	s.broadcastLocked(nil, protocol.UserEvent{Envelope: env(protocol.TypeUserLeft, ""), User: s.userLocked(mem)})
	s.m.log.Info("user left", "session", s.name, "user", mem.user.Name)
}

func (s *Session) closeAll(reason string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for _, mem := range s.members {
		if mem.client != nil {
			mem.client.Close(reason)
		}
	}
}

// sweep releases expired TTL locks and the locks of users whose heartbeat timed out.
func (s *Session) sweep() {
	s.mu.Lock()
	defer s.mu.Unlock()
	var changes []protocol.LockInfo
	for _, l := range s.locks.Expire() {
		changes = append(changes, protocol.LockInfo{Object: l.Object})
	}
	now := s.m.opts.Now()
	for _, mem := range s.members {
		if now.Sub(mem.lastSeen) <= s.m.opts.HeartbeatTimeout {
			continue
		}
		if mem.client != nil {
			s.m.log.Info("heartbeat timeout", "session", s.name, "user", mem.user.Name)
			mem.client.Close("heartbeat timeout")
		}
		for _, o := range s.locks.ReleaseAll(mem.user.ID) {
			changes = append(changes, protocol.LockInfo{Object: o})
		}
	}
	if len(changes) > 0 {
		s.broadcastLocked(nil, protocol.LockChanged{Envelope: env(protocol.TypeLockChanged, ""), Changes: changes})
	}
	for id, r := range s.requests {
		if now.After(r.expires) {
			s.dropRequestLocked(id)
		}
	}
}

// Handle processes one message from c.
func (s *Session) Handle(ctx context.Context, c *Client, e protocol.Envelope, raw []byte) {
	s.mu.Lock()
	defer s.mu.Unlock()

	mem, ok := s.members[c.UserID]
	if !ok || mem.client != c {
		return // stale connection
	}
	mem.lastSeen = s.m.opts.Now()

	if e.V != protocol.Version {
		s.sendLocked(c, errMsg(e.ID, protocol.ErrUnsupportedVersion, "server speaks protocol v1"))
		return
	}

	decode := func(v any) bool {
		if err := json.Unmarshal(raw, v); err != nil {
			s.sendLocked(c, errMsg(e.ID, protocol.ErrBadRequest, err.Error()))
			return false
		}
		return true
	}

	switch e.Type {
	case protocol.TypePing:
		s.sendLocked(c, env(protocol.TypePong, e.ID))
	case protocol.TypeLockRequest:
		var m protocol.LockRequest
		if decode(&m) {
			s.lockRequest(c, &m)
		}
	case protocol.TypeLockRelease:
		var m protocol.LockRelease
		if decode(&m) {
			s.lockRelease(c, &m)
		}
	case protocol.TypeOpSubmit:
		var m protocol.OpSubmit
		if decode(&m) {
			s.opSubmit(ctx, c, &m)
		}
	case protocol.TypeSyncSince:
		var m protocol.SyncSince
		if decode(&m) {
			s.syncSince(ctx, c, &m)
		}
	case protocol.TypePresence:
		var m protocol.PresenceMsg
		if decode(&m) {
			p := m.Presence
			mem.presence = &p
			s.broadcastLocked(c, protocol.PresenceMsg{Envelope: env(protocol.TypePresence, ""), UserID: c.UserID, Presence: p})
		}
	case protocol.TypeHistoryReq:
		var m protocol.HistoryRequest
		if decode(&m) {
			s.history(ctx, c, &m)
		}
	case protocol.TypeStateReq:
		var m protocol.StateRequest
		if decode(&m) {
			s.stateAt(ctx, c, &m)
		}
	case protocol.TypePluginManifest:
		var m protocol.PluginManifest
		if decode(&m) {
			s.pluginManifest(c, &m)
		}
	case protocol.TypePluginRequest:
		var m protocol.PluginRequest
		if decode(&m) {
			s.pluginRequest(c, &m)
		}
	case protocol.TypePluginOffer:
		var m protocol.PluginOffer
		if decode(&m) {
			s.pluginOffer(c, &m)
		}
	case protocol.TypePluginDecline:
		var m protocol.PluginDecline
		if decode(&m) {
			s.pluginDecline(c, &m)
		}
	case protocol.TypePluginReceived:
		var m protocol.PluginReceived
		if decode(&m) {
			s.pluginReceived(c, &m)
		}
	default:
		s.sendLocked(c, errMsg(e.ID, protocol.ErrBadRequest, fmt.Sprintf("unknown message type %q", e.Type)))
	}
}

func (s *Session) validRefs(c *Client, id string, objs []protocol.ObjectRef) bool {
	if len(objs) == 0 || len(objs) > s.m.opts.MaxLocksPerReq {
		s.sendLocked(c, errMsg(id, protocol.ErrBadRequest, fmt.Sprintf("need 1-%d objects", s.m.opts.MaxLocksPerReq)))
		return false
	}
	for _, o := range objs {
		if err := o.Validate(); err != nil {
			s.sendLocked(c, errMsg(id, protocol.ErrBadRequest, err.Error()))
			return false
		}
	}
	return true
}

func (s *Session) lockRequest(c *Client, m *protocol.LockRequest) {
	if !s.validRefs(c, m.ID, m.Objects) {
		return
	}
	if m.TTLms < 0 {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, "ttl_ms must not be negative"))
		return
	}
	granted, denied := s.locks.Acquire(c.UserID, m.Objects, time.Duration(m.TTLms)*time.Millisecond, m.Atomic)
	s.sendLocked(c, protocol.LockResult{Envelope: env(protocol.TypeLockResult, m.ID), Granted: nonNil(granted), Denied: nonNil(denied)})
	if len(granted) > 0 {
		changes := make([]protocol.LockInfo, len(granted))
		for i, o := range granted {
			changes[i] = protocol.LockInfo{Object: o, Holder: c.UserID}
		}
		s.broadcastLocked(c, protocol.LockChanged{Envelope: env(protocol.TypeLockChanged, ""), Changes: changes})
	}
}

func (s *Session) lockRelease(c *Client, m *protocol.LockRelease) {
	if !s.validRefs(c, m.ID, m.Objects) {
		return
	}
	released := s.locks.Release(c.UserID, m.Objects)
	if len(released) == 0 {
		return
	}
	changes := make([]protocol.LockInfo, len(released))
	for i, o := range released {
		changes[i] = protocol.LockInfo{Object: o}
	}
	s.broadcastLocked(c, protocol.LockChanged{Envelope: env(protocol.TypeLockChanged, ""), Changes: changes})
}

func (s *Session) reject(c *Client, m *protocol.OpSubmit, reason, msg string, conflicts []protocol.Conflict, missing []string) {
	s.sendLocked(c, protocol.OpReject{
		Envelope: env(protocol.TypeOpReject, m.ID), TxID: m.TxID,
		Reason: reason, Message: msg, Conflicts: conflicts, Missing: missing,
	})
}

func (s *Session) opSubmit(ctx context.Context, c *Client, m *protocol.OpSubmit) {
	if err := protocol.ValidateSubmit(m, s.m.opts.MaxOpsPerTx); err != nil {
		s.reject(c, m, protocol.RejectInvalid, err.Error(), nil, nil)
		return
	}

	// 1. The author must hold the lock of every object.
	var lockConflicts []protocol.Conflict
	for i := range m.Ops {
		o := m.Ops[i].Object()
		if !s.locks.HeldBy(c.UserID, o) {
			holder, _ := s.locks.Holder(o)
			lockConflicts = append(lockConflicts, protocol.Conflict{Object: o, Holder: holder})
		}
	}
	if len(lockConflicts) > 0 {
		s.reject(c, m, protocol.RejectLock, "lock not held", lockConflicts, nil)
		return
	}

	// 2. States: store inline states, require uploaded ones to exist.
	var missingStates []string
	for i := range m.Ops {
		op := &m.Ops[i]
		if op.AfterHash == nil {
			continue
		}
		if op.AfterState != nil {
			data := []byte(*op.AfterState)
			if blob.HashBytes(data) != *op.AfterHash {
				s.reject(c, m, protocol.RejectInvalid, fmt.Sprintf("op %s: after_state does not match after_hash", op.OpID), nil, nil)
				return
			}
			if _, err := s.m.blobs.Put(s.name, *op.AfterHash, strings.NewReader(*op.AfterState)); err != nil {
				s.reject(c, m, protocol.RejectInvalid, fmt.Sprintf("op %s: %v", op.OpID, err), nil, nil)
				return
			}
		} else if !s.m.blobs.Has(s.name, *op.AfterHash) {
			missingStates = append(missingStates, *op.AfterHash)
		}
	}
	if len(missingStates) > 0 {
		s.reject(c, m, protocol.RejectMissingState, "upload the states first (PUT /blobs/{hash})", nil, missingStates)
		return
	}

	// 3. Media must be uploaded before the op referencing it.
	var media []string
	for i := range m.Ops {
		media = append(media, m.Ops[i].MediaRefs...)
	}
	if missing := s.m.blobs.Missing(s.name, dedupe(media)); len(missing) > 0 {
		s.reject(c, m, protocol.RejectMissingMedia, "upload the media first (PUT /blobs/{hash})", nil, missing)
		return
	}

	// 4. Commit (checks before_hash against the materialized state).
	res, err := s.m.store.CommitLabeled(ctx, s.name, c.UserID, m.TxID, m.Label, m.Ops, s.m.opts.Now())
	var ce *oplog.ConflictError
	switch {
	case errors.As(err, &ce):
		s.reject(c, m, protocol.RejectStale, "object changed since before_hash", ce.Conflicts, nil)
		return
	case errors.Is(err, oplog.ErrUnknownRevert), errors.Is(err, oplog.ErrBadRevert), errors.Is(err, oplog.ErrDuplicateOp), errors.Is(err, oplog.ErrTxIDReused):
		s.reject(c, m, protocol.RejectInvalid, err.Error(), nil, nil)
		return
	case err != nil:
		s.m.log.Error("commit failed", "session", s.name, "tx", m.TxID, "err", err)
		s.sendLocked(c, errMsg(m.ID, protocol.ErrInternal, "commit failed"))
		return
	}

	for i := range m.Ops {
		s.locks.Renew(c.UserID, m.Ops[i].Object())
	}
	s.sendLocked(c, protocol.OpAck{Envelope: env(protocol.TypeOpAck, m.ID), TxID: m.TxID, TS: res.TS, Seqs: res.Seqs})
	if res.Duplicate {
		return // already broadcast when it was first committed
	}

	tx := protocol.Transaction{TxID: m.TxID, Author: c.UserID, TS: res.TS, Label: m.Label, Ops: m.Ops}
	for i := range tx.Ops {
		tx.Ops[i].Seq = res.Seqs[i]
		if st := tx.Ops[i].AfterState; st != nil && len(*st) > s.m.opts.InlineStateLimit {
			tx.Ops[i].AfterState = nil
		}
	}
	s.broadcastLocked(c, protocol.OpBroadcast{Envelope: env(protocol.TypeOpBroadcast, ""), Transaction: tx})
}

func (s *Session) syncSince(ctx context.Context, c *Client, m *protocol.SyncSince) {
	sess, err := s.m.store.GetSession(ctx, s.name)
	if err != nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrInternal, ""))
		return
	}
	behind := sess.Seq - m.LastSeq
	if m.LastSeq < 0 || behind < 0 || behind > s.m.opts.SnapshotThreshold {
		seq, objs, err := s.m.store.Snapshot(ctx, s.name)
		if err != nil {
			s.sendLocked(c, errMsg(m.ID, protocol.ErrInternal, ""))
			return
		}
		s.sendLocked(c, protocol.SyncSnapshot{Envelope: env(protocol.TypeSyncSnapshot, m.ID), Seq: seq, Objects: objs})
		return
	}
	txs, err := s.m.store.OpsSince(ctx, s.name, m.LastSeq, int(behind))
	if err != nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrInternal, ""))
		return
	}
	s.sendLocked(c, protocol.SyncOps{Envelope: env(protocol.TypeSyncOps, m.ID), Seq: sess.Seq, Transactions: nonNil(txs)})
}

func (s *Session) history(ctx context.Context, c *Client, m *protocol.HistoryRequest) {
	if m.Limit < 1 || m.Limit > protocol.MaxHistoryLimit {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, fmt.Sprintf("limit must be 1-%d", protocol.MaxHistoryLimit)))
		return
	}
	txs, more, err := s.m.store.History(ctx, s.name, m.BeforeSeq, m.Limit)
	if err != nil {
		s.m.log.Error("history failed", "session", s.name, "err", err)
		s.sendLocked(c, errMsg(m.ID, protocol.ErrInternal, ""))
		return
	}
	s.sendLocked(c, protocol.HistoryResult{Envelope: env(protocol.TypeHistoryRes, m.ID), Transactions: txs, More: more})
}

func (s *Session) stateAt(ctx context.Context, c *Client, m *protocol.StateRequest) {
	sess, err := s.m.store.GetSession(ctx, s.name)
	if err != nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrInternal, ""))
		return
	}
	if m.Seq < 0 || m.Seq > sess.Seq {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, fmt.Sprintf("seq must be 0-%d", sess.Seq)))
		return
	}
	objs, err := s.m.store.StateAt(ctx, s.name, m.Seq)
	if err != nil {
		s.m.log.Error("state failed", "session", s.name, "err", err)
		s.sendLocked(c, errMsg(m.ID, protocol.ErrInternal, ""))
		return
	}
	s.sendLocked(c, protocol.StateResult{Envelope: env(protocol.TypeStateRes, m.ID), Seq: m.Seq, Objects: objs})
}

// ---------------------------------------------------------------------------

func (s *Session) userLocked(mem *member) protocol.User {
	return protocol.User{ID: mem.user.ID, Name: mem.user.Name, Color: mem.user.Color, Online: mem.client != nil, Presence: mem.presence}
}

// usersLocked lists every user that ever joined, with live status.
func (s *Session) usersLocked(ctx context.Context) ([]protocol.User, error) {
	stored, err := s.m.store.ListUsers(ctx, s.name)
	if err != nil {
		return nil, err
	}
	out := make([]protocol.User, 0, len(stored))
	for _, u := range stored {
		if mem, ok := s.members[u.ID]; ok {
			out = append(out, s.userLocked(mem))
		} else {
			out = append(out, protocol.User{ID: u.ID, Name: u.Name, Color: u.Color})
		}
	}
	sort.SliceStable(out, func(i, j int) bool { return out[i].Online && !out[j].Online })
	return out, nil
}

func (s *Session) sendLocked(c *Client, v any) {
	b, err := json.Marshal(v)
	if err != nil {
		s.m.log.Error("marshal failed", "err", err)
		return
	}
	c.enqueue(b)
}

// broadcastLocked sends v to every connected member except `except`.
func (s *Session) broadcastLocked(except *Client, v any) {
	b, err := json.Marshal(v)
	if err != nil {
		s.m.log.Error("marshal failed", "err", err)
		return
	}
	for _, mem := range s.members {
		if mem.client != nil && mem.client != except {
			mem.client.enqueue(b)
		}
	}
}

func nonNil[T any](s []T) []T {
	if s == nil {
		return []T{}
	}
	return s
}

func dedupe(in []string) []string {
	seen := map[string]bool{}
	var out []string
	for _, s := range in {
		if !seen[s] {
			seen[s] = true
			out = append(out, s)
		}
	}
	return out
}
