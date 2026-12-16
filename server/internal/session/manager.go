// Package session is the server's runtime: authentication of hello messages,
// per-session membership and presence, locks, op validation and broadcast,
// heartbeat handling and reconnect sync.
package session

import (
	"context"
	"errors"
	"hash/fnv"
	"log/slog"
	"strings"
	"sync"
	"time"
	"unicode/utf8"

	"github.com/CedricSinger/ReaCollab/server/internal/auth"
	"github.com/CedricSinger/ReaCollab/server/internal/blob"
	"github.com/CedricSinger/ReaCollab/server/internal/lock"
	"github.com/CedricSinger/ReaCollab/server/internal/oplog"
	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

// Options tunes the session runtime. Zero values get defaults.
type Options struct {
	HeartbeatTimeout  time.Duration // locks are released after this long without a message (15s)
	SweepInterval     time.Duration // how often timeouts and lock TTLs are checked (1s)
	SnapshotThreshold int64         // sync.since answers with a snapshot beyond this many ops (1000)
	InlineStateLimit  int           // max inline after_state size in broadcasts (256 KiB)
	MaxOpsPerTx       int           // (10000)
	MaxLocksPerReq    int           // (1000)
	AuthFailureDelay  time.Duration // delay before answering a failed login (500ms)
	CreatePassword    string        // if set, creating sessions requires it
	PluginTTL         time.Duration // open plugin requests and their packages are dropped after this (24h)
	MaxPluginRequests int           // open plugin requests per user (100)
	Packages          *blob.Store   // plugin packages; nil: plugin offers are refused
	ServerVersion     string
	Now               func() time.Time
}

func (o *Options) defaults() {
	if o.HeartbeatTimeout == 0 {
		o.HeartbeatTimeout = 15 * time.Second
	}
	if o.SweepInterval == 0 {
		o.SweepInterval = time.Second
	}
	if o.SnapshotThreshold == 0 {
		o.SnapshotThreshold = 1000
	}
	if o.InlineStateLimit == 0 {
		o.InlineStateLimit = 256 << 10
	}
	if o.MaxOpsPerTx == 0 {
		o.MaxOpsPerTx = 10000
	}
	if o.MaxLocksPerReq == 0 {
		o.MaxLocksPerReq = 1000
	}
	if o.AuthFailureDelay == 0 {
		o.AuthFailureDelay = 500 * time.Millisecond
	}
	if o.PluginTTL == 0 {
		o.PluginTTL = 24 * time.Hour
	}
	if o.MaxPluginRequests == 0 {
		o.MaxPluginRequests = 100
	}
	if o.Now == nil {
		o.Now = time.Now
	}
}

// Manager owns all live sessions.
type Manager struct {
	opts   Options
	store  *oplog.Store
	blobs  *blob.Store
	tokens *auth.Tokens
	log    *slog.Logger

	mu       sync.Mutex
	sessions map[string]*Session
}

// NewManager creates a manager.
func NewManager(store *oplog.Store, blobs *blob.Store, tokens *auth.Tokens, logger *slog.Logger, opts Options) *Manager {
	opts.defaults()
	if logger == nil {
		logger = slog.Default()
	}
	return &Manager{opts: opts, store: store, blobs: blobs, tokens: tokens, log: logger, sessions: map[string]*Session{}}
}

// Run performs periodic housekeeping until ctx is done.
func (m *Manager) Run(ctx context.Context) {
	t := time.NewTicker(m.opts.SweepInterval)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-t.C:
			m.tokens.Sweep()
			for _, s := range m.liveSessions() {
				s.sweep()
			}
		}
	}
}

// CloseAll disconnects every client (server shutdown).
func (m *Manager) CloseAll(reason string) {
	for _, s := range m.liveSessions() {
		s.closeAll(reason)
	}
}

func (m *Manager) liveSessions() []*Session {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make([]*Session, 0, len(m.sessions))
	for _, s := range m.sessions {
		out = append(out, s)
	}
	return out
}

func (m *Manager) session(name string) *Session {
	m.mu.Lock()
	defer m.mu.Unlock()
	s, ok := m.sessions[name]
	if !ok {
		s = &Session{name: name, m: m, locks: lock.New(m.opts.Now), members: map[string]*member{},
			manifests: map[string]*protocol.UserManifest{}, requests: map[string]*pluginRequest{}}
		m.sessions[name] = s
	}
	return s
}

func errMsg(id, code, msg string) *protocol.Error {
	return &protocol.Error{Envelope: env(protocol.TypeError, id), Code: code, Message: msg}
}

// Join authenticates hello and attaches the client to its session. On success
// the welcome message is queued as the client's first message.
func (m *Manager) Join(ctx context.Context, c *Client, h *protocol.Hello) (*Session, *protocol.Error) {
	if h.V != protocol.Version {
		return nil, errMsg(h.ID, protocol.ErrUnsupportedVersion, "server speaks protocol v1")
	}
	if !protocol.ValidSessionName(h.Session) {
		return nil, errMsg(h.ID, protocol.ErrBadRequest, "invalid session name")
	}
	now := m.opts.Now()

	var user oplog.User
	if h.Token != "" {
		info, ok := m.tokens.Lookup(h.Token)
		if !ok || info.Session != h.Session {
			return nil, m.authFailed(ctx, h.ID, "invalid or expired token")
		}
		u, err := m.store.GetUser(ctx, h.Session, info.UserID)
		if err != nil {
			return nil, m.authFailed(ctx, h.ID, "unknown user")
		}
		user = u
	} else {
		name := strings.TrimSpace(h.UserName)
		if name == "" || utf8.RuneCountInString(name) > 64 {
			return nil, errMsg(h.ID, protocol.ErrBadRequest, "user_name must be 1-64 characters")
		}
		if e := m.checkPassword(ctx, h); e != nil {
			return nil, e
		}
		color := h.Color
		if color == "" {
			color = defaultColor(name)
		}
		u, err := m.store.GetOrCreateUser(ctx, h.Session, name, color, now)
		if err != nil {
			m.log.Error("user lookup failed", "session", h.Session, "err", err)
			return nil, errMsg(h.ID, protocol.ErrInternal, "")
		}
		user = u
	}

	token, exp := m.tokens.Issue(h.Session, user.ID)
	c.UserID = user.ID
	s := m.session(h.Session)
	if err := s.attach(ctx, c, user, token, exp, h.ID); err != nil {
		m.log.Error("attach failed", "session", h.Session, "err", err)
		return nil, errMsg(h.ID, protocol.ErrInternal, "")
	}
	m.log.Info("user joined", "session", h.Session, "user", user.Name, "client", h.ClientVersion, "reaper", h.ReaperVersion)
	return s, nil
}

// checkPassword verifies the session password, creating the session if requested.
func (m *Manager) checkPassword(ctx context.Context, h *protocol.Hello) *protocol.Error {
	sess, err := m.store.GetSession(ctx, h.Session)
	if errors.Is(err, oplog.ErrNotFound) {
		if !h.Create {
			return errMsg(h.ID, protocol.ErrSessionNotFound, "no such session")
		}
		if m.opts.CreatePassword != "" && !auth.ConstantTimeEqual(h.CreatePassword, m.opts.CreatePassword) {
			return m.authFailed(ctx, h.ID, "creating sessions requires the server's create password")
		}
		if h.Password == "" {
			return errMsg(h.ID, protocol.ErrBadRequest, "a session password is required")
		}
		hash, err := auth.HashPassword(h.Password)
		if err != nil {
			return errMsg(h.ID, protocol.ErrInternal, "")
		}
		err = m.store.CreateSession(ctx, h.Session, hash, m.opts.Now())
		if errors.Is(err, oplog.ErrExists) {
			return m.checkPassword(ctx, &protocol.Hello{Envelope: h.Envelope, Session: h.Session, Password: h.Password})
		}
		if err != nil {
			m.log.Error("create session failed", "session", h.Session, "err", err)
			return errMsg(h.ID, protocol.ErrInternal, "")
		}
		m.log.Info("session created", "session", h.Session)
		return nil
	}
	if err != nil {
		m.log.Error("load session failed", "session", h.Session, "err", err)
		return errMsg(h.ID, protocol.ErrInternal, "")
	}
	if !auth.CheckPassword(sess.PasswordHash, h.Password) {
		return m.authFailed(ctx, h.ID, "wrong password")
	}
	return nil
}

func (m *Manager) authFailed(ctx context.Context, id, msg string) *protocol.Error {
	select { // slow down password guessing
	case <-time.After(m.opts.AuthFailureDelay):
	case <-ctx.Done():
	}
	return errMsg(id, protocol.ErrAuthFailed, msg)
}

var palette = []string{"#e6194b", "#3cb44b", "#4363d8", "#f58231", "#911eb4", "#42d4f4", "#f032e6", "#bfef45", "#469990", "#9a6324"}

func defaultColor(name string) string {
	h := fnv.New32a()
	h.Write([]byte(strings.ToLower(name)))
	return palette[h.Sum32()%uint32(len(palette))]
}

func env(typ, id string) protocol.Envelope {
	return protocol.Envelope{Type: typ, ID: id, V: protocol.Version}
}
