package oplog

import (
	"context"
	"errors"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

var (
	ctx  = context.Background()
	now  = time.Date(2026, 12, 15, 18, 0, 0, 0, time.UTC)
	trk  = protocol.ObjectRef{Type: "track", ID: "{00000000-0000-0000-0000-00000000000A}"}
	trk2 = protocol.ObjectRef{Type: "track", ID: "{00000000-0000-0000-0000-00000000000B}"}
)

func h(c byte) *string {
	s := strings.Repeat(string(c), 64)
	return &s
}

func newStore(t *testing.T) *Store {
	t.Helper()
	s, err := Open(":memory:")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { s.Close() })
	if err := s.CreateSession(ctx, "demo", "hash", now); err != nil {
		t.Fatal(err)
	}
	return s
}

func op(id, kind string, o protocol.ObjectRef, before, after *string) protocol.Op {
	return protocol.Op{OpID: id, Kind: kind, ObjectType: o.Type, ObjectID: o.ID, BeforeHash: before, AfterHash: after}
}

func TestSessionsAndUsers(t *testing.T) {
	s := newStore(t)
	if err := s.CreateSession(ctx, "demo", "x", now); !errors.Is(err, ErrExists) {
		t.Fatalf("duplicate session: %v", err)
	}
	if _, err := s.GetSession(ctx, "nope"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("missing session: %v", err)
	}
	u1, err := s.GetOrCreateUser(ctx, "demo", "Alice", "#f00", now)
	if err != nil {
		t.Fatal(err)
	}
	u2, err := s.GetOrCreateUser(ctx, "demo", "alice", "", now) // case-insensitive
	if err != nil {
		t.Fatal(err)
	}
	if u1.ID != u2.ID || u2.Color != "#f00" {
		t.Fatalf("users differ: %+v %+v", u1, u2)
	}
	users, _ := s.ListUsers(ctx, "demo")
	if len(users) != 1 {
		t.Fatalf("users = %v", users)
	}
}

func TestCommitAndConflicts(t *testing.T) {
	s := newStore(t)

	res, err := s.Commit(ctx, "demo", "alice", "tx1", []protocol.Op{
		op("o1", "create", trk, nil, h('a')),
		op("o2", "create", trk2, nil, h('b')),
	}, now)
	if err != nil {
		t.Fatal(err)
	}
	if len(res.Seqs) != 2 || res.Seqs[0] != 1 || res.Seqs[1] != 2 {
		t.Fatalf("seqs = %v", res.Seqs)
	}

	// Stale before_hash: nothing of the transaction may be applied.
	_, err = s.Commit(ctx, "demo", "bob", "tx2", []protocol.Op{
		op("o3", "edit", trk, h('a'), h('c')),
		op("o4", "edit", trk2, h('z'), h('d')),
	}, now)
	var ce *ConflictError
	if !errors.As(err, &ce) || len(ce.Conflicts) != 1 || ce.Conflicts[0].Object != trk2 || *ce.Conflicts[0].CurrentHash != *h('b') {
		t.Fatalf("expected conflict on trk2, got %v", err)
	}
	if cur, _ := s.ObjectHash(ctx, "demo", trk); *cur != *h('a') {
		t.Fatal("rejected transaction was partially applied")
	}

	// Create on an existing object is a conflict, too.
	if _, err := s.Commit(ctx, "demo", "bob", "tx3", []protocol.Op{op("o5", "create", trk, nil, h('e'))}, now); !errors.As(err, &ce) {
		t.Fatalf("create on existing: %v", err)
	}

	// Valid edit, then delete.
	if _, err := s.Commit(ctx, "demo", "alice", "tx4", []protocol.Op{op("o6", "edit", trk, h('a'), h('f'))}, now); err != nil {
		t.Fatal(err)
	}
	res, err = s.Commit(ctx, "demo", "alice", "tx5", []protocol.Op{op("o7", "delete", trk2, h('b'), nil)}, now)
	if err != nil || res.Seqs[0] != 4 {
		t.Fatalf("delete: %v %v", res, err)
	}

	seq, objs, err := s.Snapshot(ctx, "demo")
	if err != nil {
		t.Fatal(err)
	}
	if seq != 4 || len(objs) != 1 || objs[0].Object != trk || objs[0].Hash != *h('f') || objs[0].Seq != 3 {
		t.Fatalf("snapshot = %d %+v", seq, objs)
	}
}

func TestCommitIdempotentAndDuplicates(t *testing.T) {
	s := newStore(t)
	ops := []protocol.Op{op("o1", "create", trk, nil, h('a'))}
	first, err := s.Commit(ctx, "demo", "alice", "tx1", ops, now)
	if err != nil {
		t.Fatal(err)
	}
	again, err := s.Commit(ctx, "demo", "alice", "tx1", ops, now.Add(time.Minute))
	if err != nil || !again.Duplicate || again.Seqs[0] != first.Seqs[0] {
		t.Fatalf("resubmit: %+v %v", again, err)
	}
	if _, err := s.Commit(ctx, "demo", "bob", "tx1", ops, now); !errors.Is(err, ErrTxIDReused) {
		t.Fatalf("tx id reuse: %v", err)
	}
	if _, err := s.Commit(ctx, "demo", "alice", "tx2", []protocol.Op{op("o1", "edit", trk, h('a'), h('b'))}, now); !errors.Is(err, ErrDuplicateOp) {
		t.Fatalf("op id reuse: %v", err)
	}
	bad := "missing"
	undo := op("o9", "undo", trk, h('a'), nil)
	undo.RevertsOpID = &bad
	if _, err := s.Commit(ctx, "demo", "alice", "tx3", []protocol.Op{undo}, now); !errors.Is(err, ErrUnknownRevert) {
		t.Fatalf("unknown revert: %v", err)
	}
}

func TestOpsSince(t *testing.T) {
	s := newStore(t)
	s.Commit(ctx, "demo", "alice", "tx1", []protocol.Op{op("o1", "create", trk, nil, h('a')), op("o2", "create", trk2, nil, h('b'))}, now)
	op3 := op("o3", "edit", trk, h('a'), h('c'))
	op3.MediaRefs = []string{*h('m')}
	op3.FxRefs = []protocol.FxRef{{Format: "VST3", ID: "x", Name: "ReaEQ"}}
	s.Commit(ctx, "demo", "bob", "tx2", []protocol.Op{op3}, now)

	txs, err := s.OpsSince(ctx, "demo", 0, 100)
	if err != nil {
		t.Fatal(err)
	}
	if len(txs) != 2 || len(txs[0].Ops) != 2 || txs[1].Author != "bob" {
		t.Fatalf("txs = %+v", txs)
	}
	got := txs[1].Ops[0]
	if got.Seq != 3 || got.MediaRefs[0] != *h('m') || got.FxRefs[0].Name != "ReaEQ" || got.BeforeHash == nil || *got.AfterHash != *h('c') {
		t.Fatalf("op roundtrip: %+v", got)
	}
	if txs[0].Ops[0].BeforeHash != nil {
		t.Fatal("NULL before_hash should stay nil")
	}

	// A limit never splits a transaction.
	txs, _ = s.OpsSince(ctx, "demo", 0, 1)
	if len(txs) != 1 || len(txs[0].Ops) != 2 {
		t.Fatalf("limited: %+v", txs)
	}
	txs, _ = s.OpsSince(ctx, "demo", 2, 100)
	if len(txs) != 1 || txs[0].TxID != "tx2" {
		t.Fatalf("since 2: %+v", txs)
	}
}

func TestPersistsOnDisk(t *testing.T) {
	path := filepath.Join(t.TempDir(), "rc.db")
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	s.CreateSession(ctx, "demo", "hash", now)
	s.Commit(ctx, "demo", "alice", "tx1", []protocol.Op{op("o1", "create", trk, nil, h('a'))}, now)
	s.Close()

	s, err = Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	sess, err := s.GetSession(ctx, "demo")
	if err != nil || sess.Seq != 1 {
		t.Fatalf("reopened: %+v %v", sess, err)
	}
}

func TestHistoryAndLabels(t *testing.T) {
	s := newStore(t)
	// tx1: seqs 1-2, tx2..tx5: one op each (seqs 3-6).
	if _, err := s.CommitLabeled(ctx, "demo", "alice", "tx1", "Add tracks",
		[]protocol.Op{op("o1", "create", trk, nil, h('a')), op("o2", "create", trk2, nil, h('b'))}, now); err != nil {
		t.Fatal(err)
	}
	prev := h('a')
	for i, c := range []byte{'c', 'd', 'e', 'f'} {
		id := string(rune('2' + i))
		if _, err := s.Commit(ctx, "demo", "bob", "tx"+id, []protocol.Op{op("o"+id+"x", "edit", trk, prev, h(c))}, now); err != nil {
			t.Fatal(err)
		}
		prev = h(c)
	}

	txs, more, err := s.History(ctx, "demo", 0, 2)
	if err != nil {
		t.Fatal(err)
	}
	if !more || len(txs) != 2 || txs[0].TxID != "tx4" || txs[1].TxID != "tx5" || txs[1].Ops[0].Seq != 6 {
		t.Fatalf("newest page: more=%v %+v", more, txs)
	}
	txs, more, _ = s.History(ctx, "demo", txs[0].Ops[0].Seq, 10)
	if more || len(txs) != 3 || txs[0].TxID != "tx1" || len(txs[0].Ops) != 2 || txs[0].Label != "Add tracks" {
		t.Fatalf("older page: more=%v %+v", more, txs)
	}
	if txs[1].Label != "" {
		t.Fatalf("unlabeled tx has label %q", txs[1].Label)
	}
	txs, more, _ = s.History(ctx, "demo", 1, 10)
	if more || len(txs) != 0 {
		t.Fatalf("before the first: more=%v %+v", more, txs)
	}
	since, _ := s.OpsSince(ctx, "demo", 0, 100)
	if since[0].Label != "Add tracks" {
		t.Fatalf("OpsSince label = %q", since[0].Label)
	}
}

func TestStateAt(t *testing.T) {
	s := newStore(t)
	s.Commit(ctx, "demo", "alice", "tx1", []protocol.Op{op("o1", "create", trk, nil, h('a')), op("o2", "create", trk2, nil, h('b'))}, now)
	s.Commit(ctx, "demo", "alice", "tx2", []protocol.Op{op("o3", "edit", trk, h('a'), h('c'))}, now)
	s.Commit(ctx, "demo", "alice", "tx3", []protocol.Op{op("o4", "delete", trk2, h('b'), nil)}, now)

	check := func(seq int64, want map[string]string) {
		t.Helper()
		got, err := s.StateAt(ctx, "demo", seq)
		if err != nil {
			t.Fatal(err)
		}
		m := map[string]string{}
		for _, o := range got {
			m[o.Object.ID] = o.Hash
		}
		if len(m) != len(want) {
			t.Fatalf("seq %d: %v, want %v", seq, m, want)
		}
		for k, v := range want {
			if m[k] != v {
				t.Fatalf("seq %d: %v, want %v", seq, m, want)
			}
		}
	}
	check(0, map[string]string{})
	check(2, map[string]string{trk.ID: *h('a'), trk2.ID: *h('b')})
	check(3, map[string]string{trk.ID: *h('c'), trk2.ID: *h('b')})
	check(4, map[string]string{trk.ID: *h('c')})
}

func TestRevertsOnlyOwnOpsOfTheSameObject(t *testing.T) {
	s := newStore(t)
	s.Commit(ctx, "demo", "alice", "tx1", []protocol.Op{op("o1", "create", trk, nil, h('a')), op("o2", "create", trk2, nil, h('b'))}, now)
	s.Commit(ctx, "demo", "alice", "tx2", []protocol.Op{op("o3", "edit", trk, h('a'), h('c'))}, now)

	revert := func(id, author string, o protocol.ObjectRef, before, after *string, reverts string) error {
		u := op(id, "undo", o, before, after)
		u.RevertsOpID = &reverts
		_, err := s.Commit(ctx, "demo", author, "tx-"+id, []protocol.Op{u}, now)
		return err
	}
	if err := revert("u1", "bob", trk, h('c'), h('a'), "o3"); !errors.Is(err, ErrBadRevert) {
		t.Fatalf("someone else's op: %v", err)
	}
	if err := revert("u2", "alice", trk2, h('b'), h('a'), "o3"); !errors.Is(err, ErrBadRevert) {
		t.Fatalf("other object: %v", err)
	}
	if err := revert("u3", "alice", trk, h('c'), h('a'), "o3"); err != nil {
		t.Fatalf("own op: %v", err)
	}
}

func TestMigratesSchemaV1(t *testing.T) {
	path := filepath.Join(t.TempDir(), "v1.db")
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	// Turn it into a v1 database: ops without the label column.
	for _, stmt := range []string{
		`ALTER TABLE ops DROP COLUMN label`,
		`PRAGMA user_version = 1`,
	} {
		if _, err := s.db.Exec(stmt); err != nil {
			t.Fatal(err)
		}
	}
	s.CreateSession(ctx, "demo", "hash", now)
	if _, err := s.db.Exec(`INSERT INTO ops (session, seq, tx_id, op_id, author, ts, kind, object_type, object_id, after_hash)
		VALUES ('demo', 1, 'tx1', 'o1', 'alice', ?, 'create', 'track', ?, ?)`, fmtTime(now), trk.ID, *h('a')); err != nil {
		t.Fatal(err)
	}
	if _, err := s.db.Exec(`INSERT INTO objects (session, object_type, object_id, hash, seq) VALUES ('demo', 'track', ?, ?, 1)`,
		trk.ID, *h('a')); err != nil {
		t.Fatal(err)
	}
	if _, err := s.db.Exec(`UPDATE sessions SET seq = 1`); err != nil {
		t.Fatal(err)
	}
	s.Close()

	s, err = Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	var v int
	s.db.QueryRow(`PRAGMA user_version`).Scan(&v)
	if v != schemaVersion {
		t.Fatalf("user_version = %d", v)
	}
	txs, _, err := s.History(ctx, "demo", 0, 10)
	if err != nil || len(txs) != 1 || txs[0].Label != "" {
		t.Fatalf("old ops after migration: %+v %v", txs, err)
	}
	if _, err := s.CommitLabeled(ctx, "demo", "alice", "tx2", "Edit", []protocol.Op{op("o2", "edit", trk, h('a'), h('b'))}, now); err != nil {
		t.Fatal(err)
	}
}
