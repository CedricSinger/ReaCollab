// Package protocol defines the WebSocket messages exchanged between the
// ReaCollab extension and the server. See docs/protocol.md.
package protocol

import (
	"errors"
	"fmt"
	"regexp"
	"strings"
	"time"
)

// Version is the protocol version carried in every message's "v" field.
const Version = 1

// Message types.
const (
	TypeHello        = "hello"
	TypeWelcome      = "welcome"
	TypePing         = "ping"
	TypePong         = "pong"
	TypeError        = "error"
	TypeLockRequest  = "lock.request"
	TypeLockRelease  = "lock.release"
	TypeLockResult   = "lock.result"
	TypeLockChanged  = "lock.changed"
	TypeOpSubmit     = "op.submit"
	TypeOpAck        = "op.ack"
	TypeOpReject     = "op.reject"
	TypeOpBroadcast  = "op.broadcast"
	TypeSyncSince    = "sync.since"
	TypeSyncOps      = "sync.ops"
	TypeSyncSnapshot = "sync.snapshot"
	TypeHistoryReq   = "history.request"
	TypeHistoryRes   = "history.result"
	TypeStateReq     = "state.request"
	TypeStateRes     = "state.result"
	TypePresence     = "presence"
	TypeUserJoined   = "user.joined"
	TypeUserLeft     = "user.left"

	TypePluginManifest = "plugin.manifest"
	TypePluginRequest  = "plugin.request"
	TypePluginOffer    = "plugin.offer"
	TypePluginDecline  = "plugin.decline"
	TypePluginReceived = "plugin.received"
)

// Error codes used in "error" messages.
const (
	ErrBadRequest         = "bad_request"
	ErrUnsupportedVersion = "unsupported_version"
	ErrAuthFailed         = "auth_failed"
	ErrSessionNotFound    = "session_not_found"
	ErrForbidden          = "forbidden"
	ErrNotImplemented     = "not_implemented"
	ErrNotFound           = "not_found"
	ErrInternal           = "internal"
)

// Reject reasons used in "op.reject".
const (
	RejectLock         = "lock"
	RejectStale        = "stale_before_hash"
	RejectMissingState = "missing_state"
	RejectMissingMedia = "missing_media"
	RejectInvalid      = "invalid"
)

// Envelope is the common header of every message.
type Envelope struct {
	Type string `json:"type"`
	ID   string `json:"id,omitempty"`
	V    int    `json:"v"`
}

// Object types.
const (
	ObjTrack     = "track"
	ObjMaster    = "master"
	ObjTracklist = "tracklist"
	ObjTempo     = "tempo"
	ObjMarkers   = "markers"
	ObjProject   = "project"
	// ObjRender is the rendered audio of a track (id: the track's GUID) for
	// participants who miss one of its plugins (remote rendering, M8).
	ObjRender = "render"
)

// ObjectRef identifies a synced object.
type ObjectRef struct {
	Type string `json:"type"`
	ID   string `json:"id"`
}

// Key returns a unique string key, e.g. "track:{GUID}".
func (o ObjectRef) Key() string { return o.Type + ":" + o.ID }

func (o ObjectRef) String() string { return o.Key() }

var trackIDPattern = regexp.MustCompile(`^\{[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\}$`)

// Validate checks the object type and ID. Global objects use their type as ID.
func (o ObjectRef) Validate() error {
	switch o.Type {
	case ObjTrack, ObjRender:
		if !trackIDPattern.MatchString(o.ID) {
			return fmt.Errorf("invalid track id %q (want {GUID})", o.ID)
		}
	case ObjMaster, ObjTracklist, ObjTempo, ObjMarkers, ObjProject:
		if o.ID != o.Type {
			return fmt.Errorf("global object %q must have id %q", o.Type, o.Type)
		}
	default:
		return fmt.Errorf("unknown object type %q", o.Type)
	}
	return nil
}

var hashPattern = regexp.MustCompile(`^[0-9a-f]{64}$`)

// ValidHash reports whether s is a lowercase hex SHA-256.
func ValidHash(s string) bool { return hashPattern.MatchString(s) }

var sessionNamePattern = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$`)

// ValidSessionName reports whether s is an acceptable session name.
func ValidSessionName(s string) bool { return sessionNamePattern.MatchString(s) }

// ---------------------------------------------------------------------------
// Handshake & presence
// ---------------------------------------------------------------------------

// Hello is the first message a client sends.
type Hello struct {
	Envelope
	Session        string `json:"session"`
	Password       string `json:"password,omitempty"`
	Token          string `json:"token,omitempty"`
	UserName       string `json:"user_name"`
	Color          string `json:"color,omitempty"`
	ClientVersion  string `json:"client_version,omitempty"`
	ReaperVersion  string `json:"reaper_version,omitempty"`
	Create         bool   `json:"create,omitempty"`
	CreatePassword string `json:"create_password,omitempty"`
}

// Presence is UI-only information about a user.
type Presence struct {
	PlayState      string   `json:"play_state,omitempty"` // stopped|playing|paused|recording
	Cursor         float64  `json:"cursor,omitempty"`     // edit cursor, seconds
	SelectedTracks []string `json:"selected_tracks,omitempty"`
}

// User describes a session participant.
type User struct {
	ID       string    `json:"id"`
	Name     string    `json:"name"`
	Color    string    `json:"color"`
	Online   bool      `json:"online"`
	Presence *Presence `json:"presence,omitempty"`
}

// LockInfo is one entry of the lock table.
type LockInfo struct {
	Object ObjectRef `json:"object"`
	Holder string    `json:"holder"` // user id; "" in lock.changed means released
}

// Welcome answers a successful hello.
type Welcome struct {
	Envelope
	Session       string     `json:"session"`
	UserID        string     `json:"user_id"`
	Token         string     `json:"token"`
	TokenExpires  time.Time  `json:"token_expires"`
	Seq           int64      `json:"seq"`
	Users         []User     `json:"users"`
	Locks         []LockInfo `json:"locks"`
	ServerVersion string     `json:"server_version"`
	// Plugin manifests of the users who sent one since the server started.
	Manifests []UserManifest `json:"manifests"`
}

// PresenceMsg is sent by a client (UserID ignored) and broadcast by the server.
type PresenceMsg struct {
	Envelope
	UserID string `json:"user_id,omitempty"`
	Presence
}

// UserEvent is user.joined / user.left.
type UserEvent struct {
	Envelope
	User User `json:"user"`
}

// Error reports a failed request.
type Error struct {
	Envelope
	Code    string `json:"code"`
	Message string `json:"message,omitempty"`
}

// ---------------------------------------------------------------------------
// Locks
// ---------------------------------------------------------------------------

// LockRequest asks for locks on objects. With TTLms > 0 the locks expire
// unless renewed (implicit locks on global objects). With Atomic, either all
// objects are granted or none.
type LockRequest struct {
	Envelope
	Objects []ObjectRef `json:"objects"`
	TTLms   int64       `json:"ttl_ms,omitempty"`
	Atomic  bool        `json:"atomic,omitempty"`
}

// LockRelease releases locks held by the sender.
type LockRelease struct {
	Envelope
	Objects []ObjectRef `json:"objects"`
}

// LockResult answers lock.request.
type LockResult struct {
	Envelope
	Granted []ObjectRef `json:"granted"`
	Denied  []LockInfo  `json:"denied"`
}

// LockChanged broadcasts lock table changes.
type LockChanged struct {
	Envelope
	Changes []LockInfo `json:"changes"`
}

// ---------------------------------------------------------------------------
// Operations
// ---------------------------------------------------------------------------

// Op kinds.
const (
	KindEdit    = "edit"
	KindCreate  = "create"
	KindDelete  = "delete"
	KindUndo    = "undo"
	KindRedo    = "redo"
	KindRestore = "restore"
)

// FxRef names a plugin used by an object.
type FxRef struct {
	Format string `json:"format"`
	ID     string `json:"id"`
	Name   string `json:"name"`
}

// Op is a state-based change of one object. AfterHash is the SHA-256 of the
// normalized state and also its blob key. AfterState may carry the state
// inline (client → server on submit; server → client in broadcasts if small).
type Op struct {
	OpID        string   `json:"op_id"`
	Seq         int64    `json:"seq,omitempty"`
	Kind        string   `json:"kind"`
	ObjectType  string   `json:"object_type"`
	ObjectID    string   `json:"object_id"`
	BeforeHash  *string  `json:"before_hash"`
	AfterHash   *string  `json:"after_hash"`
	AfterState  *string  `json:"after_state,omitempty"`
	RevertsOpID *string  `json:"reverts_op_id,omitempty"`
	MediaRefs   []string `json:"media_refs,omitempty"`
	FxRefs      []FxRef  `json:"fx_refs,omitempty"`
}

// Object returns the op's object reference.
func (o *Op) Object() ObjectRef { return ObjectRef{Type: o.ObjectType, ID: o.ObjectID} }

// MaxLabelLen is the longest transaction label in bytes.
const MaxLabelLen = 256

// Transaction groups ops committed together. Label describes it for the
// history (e.g. REAPER's undo description); it may be empty.
type Transaction struct {
	TxID   string    `json:"tx_id"`
	Author string    `json:"author"`
	TS     time.Time `json:"ts"`
	Label  string    `json:"label,omitempty"`
	Ops    []Op      `json:"ops"`
}

// OpSubmit sends a transaction (ops without seq).
type OpSubmit struct {
	Envelope
	TxID  string `json:"tx_id"`
	Label string `json:"label,omitempty"`
	Ops   []Op   `json:"ops"`
}

// OpAck confirms a submitted transaction.
type OpAck struct {
	Envelope
	TxID string    `json:"tx_id"`
	TS   time.Time `json:"ts"`
	Seqs []int64   `json:"seqs"`
}

// Conflict describes why an object in a rejected transaction failed.
type Conflict struct {
	Object      ObjectRef `json:"object"`
	CurrentHash *string   `json:"current_hash,omitempty"`
	Holder      string    `json:"holder,omitempty"`
}

// OpReject rejects a submitted transaction; nothing of it was applied.
type OpReject struct {
	Envelope
	TxID      string     `json:"tx_id"`
	Reason    string     `json:"reason"`
	Message   string     `json:"message,omitempty"`
	Conflicts []Conflict `json:"conflicts,omitempty"`
	Missing   []string   `json:"missing,omitempty"`
}

// OpBroadcast distributes a committed transaction to the other clients.
type OpBroadcast struct {
	Envelope
	Transaction
}

// ---------------------------------------------------------------------------
// Sync
// ---------------------------------------------------------------------------

// SyncSince asks for everything after LastSeq.
type SyncSince struct {
	Envelope
	LastSeq int64 `json:"last_seq"`
}

// SyncOps answers sync.since with the missed transactions.
type SyncOps struct {
	Envelope
	Seq          int64         `json:"seq"`
	Transactions []Transaction `json:"transactions"`
}

// ObjectState is one object of a snapshot.
type ObjectState struct {
	Object ObjectRef `json:"object"`
	Hash   string    `json:"hash"`
	Seq    int64     `json:"seq"`
}

// SyncSnapshot answers sync.since with the full materialized state when the
// client is too far behind. States are fetched via GET /blobs/{hash}.
type SyncSnapshot struct {
	Envelope
	Seq     int64         `json:"seq"`
	Objects []ObjectState `json:"objects"`
}

// ---------------------------------------------------------------------------
// History
// ---------------------------------------------------------------------------

// MaxHistoryLimit is the most transactions one history.request returns.
const MaxHistoryLimit = 500

// HistoryRequest asks for up to Limit transactions with seq < BeforeSeq
// (BeforeSeq <= 0: the newest ones).
type HistoryRequest struct {
	Envelope
	BeforeSeq int64 `json:"before_seq"`
	Limit     int   `json:"limit"`
}

// HistoryResult answers history.request: transactions in increasing seq
// (without inline states). More tells whether older ones exist.
type HistoryResult struct {
	Envelope
	Transactions []Transaction `json:"transactions"`
	More         bool          `json:"more"`
}

// StateRequest asks for the materialized state right after Seq.
type StateRequest struct {
	Envelope
	Seq int64 `json:"seq"`
}

// StateResult answers state.request: every object that existed after Seq,
// with its hash then. States are fetched via GET /blobs/{hash}.
type StateResult struct {
	Envelope
	Seq     int64         `json:"seq"`
	Objects []ObjectState `json:"objects"`
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

// ValidateSubmit checks the structure of an op.submit (not locks or hashes
// against the current state; that is the server's job).
func ValidateSubmit(m *OpSubmit, maxOps int) error {
	if strings.TrimSpace(m.TxID) == "" {
		return errors.New("tx_id is required")
	}
	if len(m.Label) > MaxLabelLen {
		return fmt.Errorf("label is longer than %d bytes", MaxLabelLen)
	}
	if len(m.Ops) == 0 {
		return errors.New("transaction has no ops")
	}
	if len(m.Ops) > maxOps {
		return fmt.Errorf("transaction has %d ops (max %d)", len(m.Ops), maxOps)
	}
	seenObj := map[string]bool{}
	seenOp := map[string]bool{}
	for i := range m.Ops {
		op := &m.Ops[i]
		if err := validateOp(op); err != nil {
			return fmt.Errorf("op %d: %w", i, err)
		}
		k := op.Object().Key()
		if seenObj[k] {
			return fmt.Errorf("op %d: object %s appears twice in one transaction", i, k)
		}
		seenObj[k] = true
		if seenOp[op.OpID] {
			return fmt.Errorf("op %d: duplicate op_id", i)
		}
		seenOp[op.OpID] = true
	}
	return nil
}

func validateOp(op *Op) error {
	if strings.TrimSpace(op.OpID) == "" {
		return errors.New("op_id is required")
	}
	if op.Seq != 0 {
		return errors.New("seq is assigned by the server")
	}
	if err := op.Object().Validate(); err != nil {
		return err
	}
	for _, h := range []*string{op.BeforeHash, op.AfterHash} {
		if h != nil && !ValidHash(*h) {
			return fmt.Errorf("invalid hash %q", *h)
		}
	}
	for _, h := range op.MediaRefs {
		if !ValidHash(h) {
			return fmt.Errorf("invalid media ref %q", h)
		}
	}
	if op.AfterState != nil && op.AfterHash == nil {
		return errors.New("after_state given without after_hash")
	}
	global := op.ObjectType != ObjTrack && op.ObjectType != ObjRender
	switch op.Kind {
	case KindEdit:
		if op.BeforeHash == nil || op.AfterHash == nil {
			return errors.New("edit needs before_hash and after_hash")
		}
	case KindCreate:
		if op.BeforeHash != nil || op.AfterHash == nil {
			return errors.New("create needs before_hash=null and after_hash")
		}
	case KindDelete:
		if op.BeforeHash == nil || op.AfterHash != nil {
			return errors.New("delete needs before_hash and after_hash=null")
		}
		if global {
			return errors.New("global objects cannot be deleted")
		}
	case KindUndo, KindRedo:
		if op.RevertsOpID == nil || *op.RevertsOpID == "" {
			return fmt.Errorf("%s needs reverts_op_id", op.Kind)
		}
	case KindRestore:
	default:
		return fmt.Errorf("unknown kind %q", op.Kind)
	}
	if global && op.AfterHash == nil {
		return errors.New("global objects cannot be removed")
	}
	if op.Kind != KindUndo && op.Kind != KindRedo && op.RevertsOpID != nil {
		return errors.New("reverts_op_id only allowed for undo/redo")
	}
	return nil
}

// ---------------------------------------------------------------------------
// Plugins
// ---------------------------------------------------------------------------

// Limits of plugin messages.
const (
	MaxManifestPlugins = 20000
	MaxPluginField     = 1024 // bytes per string field
	MaxRequestID       = 64
)

// PluginEntry describes one installed plugin (or the plugin a request is about).
type PluginEntry struct {
	Format     string `json:"format"` // VST, VST3, CLAP, AU, JS, LV2, DX
	Name       string `json:"name"`
	Ident      string `json:"ident,omitempty"`
	File       string `json:"file,omitempty"`
	Version    string `json:"version,omitempty"`
	Instrument bool   `json:"instrument,omitempty"`
}

// UserManifest is the plugin list of one user.
type UserManifest struct {
	UserID   string        `json:"user_id"`
	Platform string        `json:"platform"` // windows, macos, linux
	Arch     string        `json:"arch"`     // x86_64, arm64, ...
	Plugins  []PluginEntry `json:"plugins"`
}

// PluginManifest is sent by a client (UserID ignored) and broadcast by the server.
type PluginManifest struct {
	Envelope
	UserManifest
}

// PluginRequest asks another user for a plugin (To); the server forwards it with From.
type PluginRequest struct {
	Envelope
	RequestID string      `json:"request_id"`
	To        string      `json:"to,omitempty"`
	From      string      `json:"from,omitempty"`
	Plugin    PluginEntry `json:"plugin"`
}

// PluginPackage describes an uploaded plugin package (PUT /packages/{hash}).
type PluginPackage struct {
	Hash     string `json:"hash"`
	Size     int64  `json:"size"`
	Format   string `json:"format"`
	Name     string `json:"name"`
	Version  string `json:"version,omitempty"`
	Platform string `json:"platform"`
	Arch     string `json:"arch"`
}

// PluginOffer answers a request with a package. Only the user a request was
// sent to can offer; the server forwards it to the requester.
type PluginOffer struct {
	Envelope
	RequestID string        `json:"request_id"`
	From      string        `json:"from,omitempty"`
	Package   PluginPackage `json:"package"`
}

// PluginDecline ends a request: the owner refuses it, or the requester
// discards it (or its offer). The server forwards it to the other side.
type PluginDecline struct {
	Envelope
	RequestID string `json:"request_id"`
	From      string `json:"from,omitempty"`
	Reason    string `json:"reason,omitempty"`
}

// PluginReceived tells the server that the requester has the package; the
// server deletes it and tells the owner (From: the requester).
type PluginReceived struct {
	Envelope
	RequestID string `json:"request_id"`
	From      string `json:"from,omitempty"`
}

func checkField(name, v string, required bool) error {
	if required && strings.TrimSpace(v) == "" {
		return fmt.Errorf("%s is required", name)
	}
	if len(v) > MaxPluginField {
		return fmt.Errorf("%s is longer than %d bytes", name, MaxPluginField)
	}
	return nil
}

// Validate checks a plugin entry's fields.
func (p *PluginEntry) Validate() error {
	for _, f := range []struct {
		name, v  string
		required bool
	}{{"format", p.Format, true}, {"name", p.Name, true}, {"ident", p.Ident, false}, {"file", p.File, false}, {"version", p.Version, false}} {
		if err := checkField(f.name, f.v, f.required); err != nil {
			return err
		}
	}
	return nil
}

// Validate checks a manifest's structure.
func (m *UserManifest) Validate() error {
	if err := checkField("platform", m.Platform, true); err != nil {
		return err
	}
	if err := checkField("arch", m.Arch, true); err != nil {
		return err
	}
	if len(m.Plugins) > MaxManifestPlugins {
		return fmt.Errorf("manifest has %d plugins (max %d)", len(m.Plugins), MaxManifestPlugins)
	}
	for i := range m.Plugins {
		if err := m.Plugins[i].Validate(); err != nil {
			return fmt.Errorf("plugin %d: %w", i, err)
		}
	}
	return nil
}

// ValidRequestID reports whether s is an acceptable request id.
func ValidRequestID(s string) bool {
	return strings.TrimSpace(s) != "" && len(s) <= MaxRequestID
}

// Validate checks a package description.
func (p *PluginPackage) Validate() error {
	if !ValidHash(p.Hash) {
		return fmt.Errorf("invalid package hash %q", p.Hash)
	}
	if p.Size <= 0 {
		return errors.New("package size must be positive")
	}
	for _, f := range []struct {
		name, v  string
		required bool
	}{{"format", p.Format, true}, {"name", p.Name, true}, {"version", p.Version, false}, {"platform", p.Platform, true}, {"arch", p.Arch, true}} {
		if err := checkField(f.name, f.v, f.required); err != nil {
			return err
		}
	}
	return nil
}
