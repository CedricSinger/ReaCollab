// Package oplog is the persistent store (SQLite): sessions, users, the
// authoritative operation log and the materialized state (current hash of
// every object). State contents live in the blob store, keyed by hash.
package oplog

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"strings"
	"time"

	"github.com/google/uuid"
	_ "modernc.org/sqlite" // driver "sqlite"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

var (
	ErrNotFound      = errors.New("not found")
	ErrExists        = errors.New("already exists")
	ErrUnknownRevert = errors.New("reverts_op_id does not exist")
	ErrDuplicateOp   = errors.New("op_id already used")
	ErrTxIDReused    = errors.New("tx_id already used by another author")
	ErrBadRevert     = errors.New("reverts_op_id must name an op of the same author on the same object")
)

// ConflictError is returned by Commit when before_hash does not match the
// current state of one or more objects.
type ConflictError struct {
	Conflicts []protocol.Conflict
}

func (e *ConflictError) Error() string {
	keys := make([]string, len(e.Conflicts))
	for i, c := range e.Conflicts {
		keys[i] = c.Object.Key()
	}
	return "stale before_hash for " + strings.Join(keys, ", ")
}

// Session is a stored session.
type Session struct {
	Name         string
	PasswordHash string
	Seq          int64
	CreatedAt    time.Time
}

// User is a stored session participant.
type User struct {
	ID    string
	Name  string
	Color string
}

// Store wraps the SQLite database.
type Store struct {
	db *sql.DB
}

const schemaVersion = 2

// migrations[v] upgrades a database from user_version v to v+1.
var migrations = map[int][]string{
	1: {`ALTER TABLE ops ADD COLUMN label TEXT`},
}

var schema = []string{
	`CREATE TABLE sessions (
		name          TEXT PRIMARY KEY,
		password_hash TEXT NOT NULL,
		seq           INTEGER NOT NULL DEFAULT 0,
		created_at    TEXT NOT NULL
	)`,
	`CREATE TABLE users (
		session    TEXT NOT NULL REFERENCES sessions(name),
		id         TEXT NOT NULL,
		name       TEXT NOT NULL COLLATE NOCASE,
		color      TEXT NOT NULL,
		created_at TEXT NOT NULL,
		PRIMARY KEY (session, id),
		UNIQUE (session, name)
	)`,
	`CREATE TABLE ops (
		session       TEXT NOT NULL REFERENCES sessions(name),
		seq           INTEGER NOT NULL,
		tx_id         TEXT NOT NULL,
		op_id         TEXT NOT NULL,
		author        TEXT NOT NULL,
		ts            TEXT NOT NULL,
		kind          TEXT NOT NULL,
		object_type   TEXT NOT NULL,
		object_id     TEXT NOT NULL,
		before_hash   TEXT,
		after_hash    TEXT,
		reverts_op_id TEXT,
		media_refs    TEXT,
		fx_refs       TEXT,
		label         TEXT,
		PRIMARY KEY (session, seq),
		UNIQUE (session, op_id)
	)`,
	`CREATE INDEX ops_tx ON ops (session, tx_id)`,
	`CREATE TABLE objects (
		session     TEXT NOT NULL REFERENCES sessions(name),
		object_type TEXT NOT NULL,
		object_id   TEXT NOT NULL,
		hash        TEXT NOT NULL,
		seq         INTEGER NOT NULL,
		PRIMARY KEY (session, object_type, object_id)
	)`,
}

// Open opens (and if needed creates) the database at path. Use ":memory:" for tests.
func Open(path string) (*Store, error) {
	dsn := path + "?_pragma=busy_timeout(5000)&_pragma=foreign_keys(1)"
	if path != ":memory:" {
		dsn += "&_pragma=journal_mode(WAL)&_pragma=synchronous(NORMAL)"
	}
	db, err := sql.Open("sqlite", dsn)
	if err != nil {
		return nil, err
	}
	// A single connection serializes writers (and keeps :memory: databases shared).
	db.SetMaxOpenConns(1)
	s := &Store{db: db}
	if err := s.migrate(); err != nil {
		db.Close()
		return nil, fmt.Errorf("migrate: %w", err)
	}
	return s, nil
}

// Close closes the database.
func (s *Store) Close() error { return s.db.Close() }

func (s *Store) migrate() error {
	var v int
	if err := s.db.QueryRow(`PRAGMA user_version`).Scan(&v); err != nil {
		return err
	}
	if v == schemaVersion {
		return nil
	}
	if v > schemaVersion {
		return fmt.Errorf("unsupported schema version %d (newer server?)", v)
	}
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if v == 0 {
		for _, stmt := range schema {
			if _, err := tx.Exec(stmt); err != nil {
				return err
			}
		}
	} else {
		for ; v < schemaVersion; v++ {
			for _, stmt := range migrations[v] {
				if _, err := tx.Exec(stmt); err != nil {
					return fmt.Errorf("migration %d: %w", v, err)
				}
			}
		}
	}
	if _, err := tx.Exec(fmt.Sprintf(`PRAGMA user_version = %d`, schemaVersion)); err != nil {
		return err
	}
	return tx.Commit()
}

func fmtTime(t time.Time) string { return t.UTC().Format(time.RFC3339Nano) }

func parseTime(s string) time.Time {
	t, _ := time.Parse(time.RFC3339Nano, s)
	return t
}

// ---------------------------------------------------------------------------
// Sessions & users
// ---------------------------------------------------------------------------

// CreateSession creates a session; ErrExists if the name is taken.
func (s *Store) CreateSession(ctx context.Context, name, passwordHash string, now time.Time) error {
	_, err := s.db.ExecContext(ctx,
		`INSERT INTO sessions (name, password_hash, created_at) VALUES (?, ?, ?)`,
		name, passwordHash, fmtTime(now))
	if err != nil && strings.Contains(err.Error(), "UNIQUE constraint") {
		return ErrExists
	}
	return err
}

// GetSession loads a session; ErrNotFound if missing.
func (s *Store) GetSession(ctx context.Context, name string) (Session, error) {
	var sess Session
	var created string
	err := s.db.QueryRowContext(ctx,
		`SELECT name, password_hash, seq, created_at FROM sessions WHERE name = ?`, name).
		Scan(&sess.Name, &sess.PasswordHash, &sess.Seq, &created)
	if errors.Is(err, sql.ErrNoRows) {
		return Session{}, ErrNotFound
	}
	sess.CreatedAt = parseTime(created)
	return sess, err
}

// GetOrCreateUser returns the user with this name (case-insensitive) or creates it.
// The user's color is updated if a non-empty color is given.
func (s *Store) GetOrCreateUser(ctx context.Context, session, name, color string, now time.Time) (User, error) {
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return User{}, err
	}
	defer tx.Rollback()

	var u User
	err = tx.QueryRowContext(ctx,
		`SELECT id, name, color FROM users WHERE session = ? AND name = ?`, session, name).
		Scan(&u.ID, &u.Name, &u.Color)
	switch {
	case errors.Is(err, sql.ErrNoRows):
		u = User{ID: uuid.NewString(), Name: name, Color: color}
		if _, err := tx.ExecContext(ctx,
			`INSERT INTO users (session, id, name, color, created_at) VALUES (?, ?, ?, ?, ?)`,
			session, u.ID, u.Name, u.Color, fmtTime(now)); err != nil {
			return User{}, err
		}
	case err != nil:
		return User{}, err
	case color != "" && color != u.Color:
		u.Color = color
		if _, err := tx.ExecContext(ctx,
			`UPDATE users SET color = ? WHERE session = ? AND id = ?`, color, session, u.ID); err != nil {
			return User{}, err
		}
	}
	return u, tx.Commit()
}

// GetUser loads a user by ID.
func (s *Store) GetUser(ctx context.Context, session, id string) (User, error) {
	var u User
	err := s.db.QueryRowContext(ctx,
		`SELECT id, name, color FROM users WHERE session = ? AND id = ?`, session, id).
		Scan(&u.ID, &u.Name, &u.Color)
	if errors.Is(err, sql.ErrNoRows) {
		return User{}, ErrNotFound
	}
	return u, err
}

// ListUsers returns all users of a session in creation order.
func (s *Store) ListUsers(ctx context.Context, session string) ([]User, error) {
	rows, err := s.db.QueryContext(ctx,
		`SELECT id, name, color FROM users WHERE session = ? ORDER BY created_at, id`, session)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []User
	for rows.Next() {
		var u User
		if err := rows.Scan(&u.ID, &u.Name, &u.Color); err != nil {
			return nil, err
		}
		out = append(out, u)
	}
	return out, rows.Err()
}

// ---------------------------------------------------------------------------
// Operation log
// ---------------------------------------------------------------------------

// CommitResult describes a committed transaction.
type CommitResult struct {
	Seqs      []int64
	TS        time.Time
	Duplicate bool // the tx_id was already committed; nothing new was written
}

// Commit is CommitLabeled without a label.
func (s *Store) Commit(ctx context.Context, session, author, txID string, ops []protocol.Op, now time.Time) (CommitResult, error) {
	return s.CommitLabeled(ctx, session, author, txID, "", ops, now)
}

// CommitLabeled validates ops against the materialized state and appends them
// to the log atomically, assigning consecutive sequence numbers. Lock ownership
// is checked by the caller. Returns *ConflictError on stale before_hash.
func (s *Store) CommitLabeled(ctx context.Context, session, author, txID, label string, ops []protocol.Op, now time.Time) (CommitResult, error) {
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return CommitResult{}, err
	}
	defer tx.Rollback()

	// Idempotency: a resubmitted transaction (e.g. after reconnect) is acknowledged again.
	if res, found, err := existingTx(ctx, tx, session, author, txID); err != nil || found {
		return res, err
	}

	var seq int64
	if err := tx.QueryRowContext(ctx, `SELECT seq FROM sessions WHERE name = ?`, session).Scan(&seq); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return CommitResult{}, ErrNotFound
		}
		return CommitResult{}, err
	}

	var conflicts []protocol.Conflict
	for i := range ops {
		op := &ops[i]
		cur, err := currentHash(ctx, tx, session, op.Object())
		if err != nil {
			return CommitResult{}, err
		}
		if !hashEq(cur, op.BeforeHash) {
			conflicts = append(conflicts, protocol.Conflict{Object: op.Object(), CurrentHash: cur})
		}
		var one int
		err = tx.QueryRowContext(ctx, `SELECT 1 FROM ops WHERE session = ? AND op_id = ?`, session, op.OpID).Scan(&one)
		if err == nil {
			return CommitResult{}, fmt.Errorf("%w: %s", ErrDuplicateOp, op.OpID)
		} else if !errors.Is(err, sql.ErrNoRows) {
			return CommitResult{}, err
		}
		if op.RevertsOpID != nil {
			// Users undo only their own changes (ARCHITECTURE.md §9).
			var rAuthor, rType, rID string
			err := tx.QueryRowContext(ctx, `SELECT author, object_type, object_id FROM ops WHERE session = ? AND op_id = ?`,
				session, *op.RevertsOpID).Scan(&rAuthor, &rType, &rID)
			if errors.Is(err, sql.ErrNoRows) {
				return CommitResult{}, fmt.Errorf("%w: %s", ErrUnknownRevert, *op.RevertsOpID)
			} else if err != nil {
				return CommitResult{}, err
			}
			if rAuthor != author || rType != op.ObjectType || rID != op.ObjectID {
				return CommitResult{}, fmt.Errorf("%w: %s", ErrBadRevert, *op.RevertsOpID)
			}
		}
	}
	if len(conflicts) > 0 {
		return CommitResult{}, &ConflictError{Conflicts: conflicts}
	}

	ts := fmtTime(now)
	res := CommitResult{TS: parseTime(ts)}
	for i := range ops {
		op := &ops[i]
		seq++
		media, err := jsonOrNull(op.MediaRefs)
		if err != nil {
			return CommitResult{}, err
		}
		fx, err := jsonOrNull(op.FxRefs)
		if err != nil {
			return CommitResult{}, err
		}
		var lbl any
		if label != "" {
			lbl = label
		}
		if _, err := tx.ExecContext(ctx, `INSERT INTO ops
			(session, seq, tx_id, op_id, author, ts, kind, object_type, object_id,
			 before_hash, after_hash, reverts_op_id, media_refs, fx_refs, label)
			VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`,
			session, seq, txID, op.OpID, author, ts, op.Kind, op.ObjectType, op.ObjectID,
			op.BeforeHash, op.AfterHash, op.RevertsOpID, media, fx, lbl); err != nil {
			return CommitResult{}, err
		}
		if op.AfterHash == nil {
			_, err = tx.ExecContext(ctx,
				`DELETE FROM objects WHERE session = ? AND object_type = ? AND object_id = ?`,
				session, op.ObjectType, op.ObjectID)
		} else {
			_, err = tx.ExecContext(ctx, `INSERT INTO objects (session, object_type, object_id, hash, seq)
				VALUES (?, ?, ?, ?, ?)
				ON CONFLICT (session, object_type, object_id) DO UPDATE SET hash = excluded.hash, seq = excluded.seq`,
				session, op.ObjectType, op.ObjectID, *op.AfterHash, seq)
		}
		if err != nil {
			return CommitResult{}, err
		}
		res.Seqs = append(res.Seqs, seq)
	}
	if _, err := tx.ExecContext(ctx, `UPDATE sessions SET seq = ? WHERE name = ?`, seq, session); err != nil {
		return CommitResult{}, err
	}
	return res, tx.Commit()
}

func existingTx(ctx context.Context, tx *sql.Tx, session, author, txID string) (CommitResult, bool, error) {
	rows, err := tx.QueryContext(ctx,
		`SELECT seq, author, ts FROM ops WHERE session = ? AND tx_id = ? ORDER BY seq`, session, txID)
	if err != nil {
		return CommitResult{}, false, err
	}
	defer rows.Close()
	var res CommitResult
	for rows.Next() {
		var seq int64
		var a, ts string
		if err := rows.Scan(&seq, &a, &ts); err != nil {
			return CommitResult{}, false, err
		}
		if a != author {
			return CommitResult{}, false, ErrTxIDReused
		}
		res.Seqs = append(res.Seqs, seq)
		res.TS = parseTime(ts)
	}
	if err := rows.Err(); err != nil {
		return CommitResult{}, false, err
	}
	res.Duplicate = len(res.Seqs) > 0
	return res, res.Duplicate, nil
}

func currentHash(ctx context.Context, tx *sql.Tx, session string, o protocol.ObjectRef) (*string, error) {
	var h string
	err := tx.QueryRowContext(ctx,
		`SELECT hash FROM objects WHERE session = ? AND object_type = ? AND object_id = ?`,
		session, o.Type, o.ID).Scan(&h)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	return &h, nil
}

func hashEq(a, b *string) bool {
	if a == nil || b == nil {
		return a == nil && b == nil
	}
	return *a == *b
}

func jsonOrNull[T any](v []T) (any, error) {
	if len(v) == 0 {
		return nil, nil
	}
	b, err := json.Marshal(v)
	return string(b), err
}

// OpsSince returns the transactions with seq > after, in order, containing at
// most limit ops (a transaction is never split; the limit may be exceeded to
// complete the last one).
func (s *Store) OpsSince(ctx context.Context, session string, after int64, limit int) ([]protocol.Transaction, error) {
	rows, err := s.db.QueryContext(ctx, `SELECT `+opColumns+`
		FROM ops WHERE session = ? AND seq > ? ORDER BY seq`, session, after)
	if err != nil {
		return nil, err
	}
	defer rows.Close()

	var out []protocol.Transaction
	n := 0
	for rows.Next() {
		op, txID, author, ts, label, err := scanOp(rows)
		if err != nil {
			return nil, err
		}
		if len(out) == 0 || out[len(out)-1].TxID != txID {
			if n >= limit {
				break
			}
			out = append(out, protocol.Transaction{TxID: txID, Author: author, TS: parseTime(ts), Label: label})
		}
		last := &out[len(out)-1]
		last.Ops = append(last.Ops, op)
		n++
	}
	return out, rows.Err()
}

// History returns up to limit whole transactions whose ops all have
// seq < before (before <= 0: no bound), in increasing seq, and whether older
// transactions exist.
func (s *Store) History(ctx context.Context, session string, before int64, limit int) ([]protocol.Transaction, bool, error) {
	if before <= 0 {
		before = math.MaxInt64
	}
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return nil, false, err
	}
	defer tx.Rollback()

	// The oldest seq of the limit+1 newest transactions below `before` (one more to see
	// whether older ones exist). Seqs of one transaction are consecutive.
	rows, err := tx.QueryContext(ctx, `SELECT MIN(seq) AS first FROM ops
		WHERE session = ? AND seq < ? GROUP BY tx_id ORDER BY first DESC LIMIT ?`, session, before, limit+1)
	if err != nil {
		return nil, false, err
	}
	var firsts []int64
	for rows.Next() {
		var f int64
		if err := rows.Scan(&f); err != nil {
			rows.Close()
			return nil, false, err
		}
		firsts = append(firsts, f)
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		return nil, false, err
	}
	more := len(firsts) > limit
	if more {
		firsts = firsts[:limit]
	}
	if len(firsts) == 0 {
		return []protocol.Transaction{}, false, nil
	}
	from := firsts[len(firsts)-1]

	rows, err = tx.QueryContext(ctx, `SELECT `+opColumns+`
		FROM ops WHERE session = ? AND seq >= ? AND seq < ? ORDER BY seq`, session, from, before)
	if err != nil {
		return nil, false, err
	}
	defer rows.Close()
	out := []protocol.Transaction{}
	for rows.Next() {
		op, txID, author, ts, label, err := scanOp(rows)
		if err != nil {
			return nil, false, err
		}
		if len(out) == 0 || out[len(out)-1].TxID != txID {
			out = append(out, protocol.Transaction{TxID: txID, Author: author, TS: parseTime(ts), Label: label})
		}
		last := &out[len(out)-1]
		last.Ops = append(last.Ops, op)
	}
	return out, more, rows.Err()
}

// StateAt returns every object that existed right after seq, with its hash then.
func (s *Store) StateAt(ctx context.Context, session string, seq int64) ([]protocol.ObjectState, error) {
	// SQLite: with MAX(), the bare columns come from the row holding the maximum.
	rows, err := s.db.QueryContext(ctx, `SELECT object_type, object_id, after_hash, MAX(seq)
		FROM ops WHERE session = ? AND seq <= ? GROUP BY object_type, object_id
		ORDER BY object_type, object_id`, session, seq)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := []protocol.ObjectState{}
	for rows.Next() {
		var o protocol.ObjectState
		var hash sql.NullString
		if err := rows.Scan(&o.Object.Type, &o.Object.ID, &hash, &o.Seq); err != nil {
			return nil, err
		}
		if hash.Valid { // deleted objects are not listed
			o.Hash = hash.String
			out = append(out, o)
		}
	}
	return out, rows.Err()
}

const opColumns = `seq, tx_id, op_id, author, ts, kind, object_type, object_id,
	before_hash, after_hash, reverts_op_id, media_refs, fx_refs, label`

func scanOp(rows *sql.Rows) (op protocol.Op, txID, author, ts, label string, err error) {
	var media, fx, lbl sql.NullString
	if err = rows.Scan(&op.Seq, &txID, &op.OpID, &author, &ts, &op.Kind, &op.ObjectType, &op.ObjectID,
		&op.BeforeHash, &op.AfterHash, &op.RevertsOpID, &media, &fx, &lbl); err != nil {
		return
	}
	if media.Valid {
		if err = json.Unmarshal([]byte(media.String), &op.MediaRefs); err != nil {
			return
		}
	}
	if fx.Valid {
		if err = json.Unmarshal([]byte(fx.String), &op.FxRefs); err != nil {
			return
		}
	}
	label = lbl.String
	return
}

// Snapshot returns the current seq and the hash of every live object.
func (s *Store) Snapshot(ctx context.Context, session string) (int64, []protocol.ObjectState, error) {
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return 0, nil, err
	}
	defer tx.Rollback()

	var seq int64
	if err := tx.QueryRowContext(ctx, `SELECT seq FROM sessions WHERE name = ?`, session).Scan(&seq); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return 0, nil, ErrNotFound
		}
		return 0, nil, err
	}
	rows, err := tx.QueryContext(ctx,
		`SELECT object_type, object_id, hash, seq FROM objects WHERE session = ? ORDER BY object_type, object_id`, session)
	if err != nil {
		return 0, nil, err
	}
	defer rows.Close()
	out := []protocol.ObjectState{}
	for rows.Next() {
		var o protocol.ObjectState
		if err := rows.Scan(&o.Object.Type, &o.Object.ID, &o.Hash, &o.Seq); err != nil {
			return 0, nil, err
		}
		out = append(out, o)
	}
	return seq, out, rows.Err()
}

// ObjectHash returns the current hash of an object (nil if it does not exist).
func (s *Store) ObjectHash(ctx context.Context, session string, o protocol.ObjectRef) (*string, error) {
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	return currentHash(ctx, tx, session, o)
}
