package ws_test

// End-to-end tests: real WebSocket clients against the full server stack.

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/coder/websocket"

	"github.com/CedricSinger/ReaCollab/server/internal/auth"
	"github.com/CedricSinger/ReaCollab/server/internal/blob"
	"github.com/CedricSinger/ReaCollab/server/internal/httpapi"
	"github.com/CedricSinger/ReaCollab/server/internal/oplog"
	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
	"github.com/CedricSinger/ReaCollab/server/internal/session"
	"github.com/CedricSinger/ReaCollab/server/internal/ws"
)

const waitFor = 3 * time.Second

type testEnv struct {
	t        *testing.T
	srv      *httptest.Server
	packages *blob.Store
}

func newEnv(t *testing.T, opts session.Options) *testEnv {
	t.Helper()
	logger := slog.New(slog.NewTextHandler(io.Discard, nil))
	store, err := oplog.Open(":memory:")
	if err != nil {
		t.Fatal(err)
	}
	blobs, err := blob.New(t.TempDir(), 1<<20)
	if err != nil {
		t.Fatal(err)
	}
	packages, err := blob.New(t.TempDir(), 1<<20)
	if err != nil {
		t.Fatal(err)
	}
	if opts.Packages == nil {
		opts.Packages = packages
	}
	tokens := auth.NewTokens(time.Hour, nil)
	if opts.AuthFailureDelay == 0 {
		opts.AuthFailureDelay = time.Millisecond
	}
	if opts.SweepInterval == 0 {
		opts.SweepInterval = 20 * time.Millisecond
	}
	mgr := session.NewManager(store, blobs, tokens, logger, opts)
	ctx, cancel := context.WithCancel(context.Background())
	go mgr.Run(ctx)

	srv := httptest.NewServer(httpapi.NewHandler(httpapi.Options{
		Logger:   logger,
		WS:       &ws.Handler{Manager: mgr, Logger: logger},
		Blobs:    &blob.Handler{Store: blobs, Auth: tokens, Logger: logger},
		Packages: &blob.Handler{Store: opts.Packages, Auth: tokens, Logger: logger, Prefix: "/packages"},
	}))
	t.Cleanup(func() {
		mgr.CloseAll("test done")
		srv.Close()
		cancel()
		store.Close()
	})
	return &testEnv{t: t, srv: srv, packages: opts.Packages}
}

// ---------------------------------------------------------------------------
// Test client
// ---------------------------------------------------------------------------

type client struct {
	t      *testing.T
	conn   *websocket.Conn
	in     chan []byte
	mu     sync.Mutex
	nextID int
	userID string
	token  string
}

func (e *testEnv) dial() *client {
	e.t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), waitFor)
	defer cancel()
	conn, _, err := websocket.Dial(ctx, "ws"+strings.TrimPrefix(e.srv.URL, "http")+"/ws", nil)
	if err != nil {
		e.t.Fatal(err)
	}
	conn.SetReadLimit(32 << 20)
	c := &client{t: e.t, conn: conn, in: make(chan []byte, 256)}
	go func() {
		defer close(c.in)
		for {
			_, data, err := conn.Read(context.Background())
			if err != nil {
				return
			}
			c.in <- data
		}
	}()
	e.t.Cleanup(func() { conn.CloseNow() })
	return c
}

func (c *client) id() string {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.nextID++
	return fmt.Sprint(c.nextID)
}

// send marshals v after filling in its envelope (v must embed protocol.Envelope).
func (c *client) send(typ string, v any) string {
	c.t.Helper()
	id := c.id()
	b, err := json.Marshal(v)
	if err != nil {
		c.t.Fatal(err)
	}
	var m map[string]any
	json.Unmarshal(b, &m)
	m["type"], m["id"], m["v"] = typ, id, protocol.Version
	b, _ = json.Marshal(m)
	ctx, cancel := context.WithTimeout(context.Background(), waitFor)
	defer cancel()
	if err := c.conn.Write(ctx, websocket.MessageText, b); err != nil {
		c.t.Fatalf("write %s: %v", typ, err)
	}
	return id
}

// expect returns the next message of the given type, skipping others.
func (c *client) expect(typ string, out any) {
	c.t.Helper()
	deadline := time.After(waitFor)
	for {
		select {
		case b, ok := <-c.in:
			if !ok {
				c.t.Fatalf("connection closed while waiting for %s", typ)
			}
			var e protocol.Envelope
			json.Unmarshal(b, &e)
			if e.Type == typ {
				if out != nil {
					if err := json.Unmarshal(b, out); err != nil {
						c.t.Fatal(err)
					}
				}
				return
			}
		case <-deadline:
			c.t.Fatalf("timeout waiting for %s", typ)
		}
	}
}

// expectNone asserts that no message of typ arrives within d.
func (c *client) expectNone(typ string, d time.Duration) {
	c.t.Helper()
	deadline := time.After(d)
	for {
		select {
		case b, ok := <-c.in:
			if !ok {
				return
			}
			var e protocol.Envelope
			json.Unmarshal(b, &e)
			if e.Type == typ {
				c.t.Fatalf("unexpected %s: %s", typ, b)
			}
		case <-deadline:
			return
		}
	}
}

func (c *client) expectClosed() {
	c.t.Helper()
	deadline := time.After(waitFor)
	for {
		select {
		case _, ok := <-c.in:
			if !ok {
				return
			}
		case <-deadline:
			c.t.Fatal("connection was not closed")
		}
	}
}

func (e *testEnv) join(sessionName, user, password string, create bool) (*client, protocol.Welcome) {
	e.t.Helper()
	c := e.dial()
	c.send(protocol.TypeHello, protocol.Hello{Session: sessionName, UserName: user, Password: password, Create: create})
	var w protocol.Welcome
	c.expect(protocol.TypeWelcome, &w)
	c.userID, c.token = w.UserID, w.Token
	return c, w
}

func (e *testEnv) rejoin(sessionName, token string) (*client, protocol.Welcome) {
	e.t.Helper()
	c := e.dial()
	c.send(protocol.TypeHello, protocol.Hello{Session: sessionName, Token: token})
	var w protocol.Welcome
	c.expect(protocol.TypeWelcome, &w)
	c.userID, c.token = w.UserID, w.Token
	return c, w
}

func track(n int) protocol.ObjectRef {
	return protocol.ObjectRef{Type: "track", ID: fmt.Sprintf("{00000000-0000-0000-0000-%012d}", n)}
}

func sha(s string) string {
	sum := sha256.Sum256([]byte(s))
	return hex.EncodeToString(sum[:])
}

func ptr(s string) *string { return &s }

func (c *client) lock(objs ...protocol.ObjectRef) protocol.LockResult {
	c.t.Helper()
	c.send(protocol.TypeLockRequest, protocol.LockRequest{Objects: objs})
	var r protocol.LockResult
	c.expect(protocol.TypeLockResult, &r)
	return r
}

// create submits a create op with inline state and expects an ack.
func (c *client) create(txID string, o protocol.ObjectRef, state string) protocol.OpAck {
	c.t.Helper()
	c.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: txID, Ops: []protocol.Op{{
		OpID: txID + "-op", Kind: "create", ObjectType: o.Type, ObjectID: o.ID,
		AfterHash: ptr(sha(state)), AfterState: ptr(state),
	}}})
	var ack protocol.OpAck
	c.expect(protocol.TypeOpAck, &ack)
	return ack
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

func TestHandshake(t *testing.T) {
	e := newEnv(t, session.Options{})

	alice, w := e.join("demo", "Alice", "pw", true)
	if w.Seq != 0 || len(w.Users) != 1 || !w.Users[0].Online || w.Token == "" {
		t.Fatalf("welcome = %+v", w)
	}

	bob, w2 := e.join("demo", "Bob", "pw", false)
	if len(w2.Users) != 2 {
		t.Fatalf("bob sees %d users", len(w2.Users))
	}
	var joined protocol.UserEvent
	alice.expect(protocol.TypeUserJoined, &joined)
	if joined.User.Name != "Bob" || !joined.User.Online {
		t.Fatalf("user.joined = %+v", joined)
	}

	// Wrong password, unknown session, wrong first message.
	for _, tc := range []struct {
		hello protocol.Hello
		code  string
	}{
		{protocol.Hello{Session: "demo", UserName: "Eve", Password: "nope"}, protocol.ErrAuthFailed},
		{protocol.Hello{Session: "other", UserName: "Eve", Password: "pw"}, protocol.ErrSessionNotFound},
		{protocol.Hello{Session: "../x", UserName: "Eve", Password: "pw"}, protocol.ErrBadRequest},
		{protocol.Hello{Session: "demo", Token: "forged"}, protocol.ErrAuthFailed},
	} {
		c := e.dial()
		c.send(protocol.TypeHello, tc.hello)
		var er protocol.Error
		c.expect(protocol.TypeError, &er)
		if er.Code != tc.code {
			t.Errorf("%+v: code %q, want %q", tc.hello, er.Code, tc.code)
		}
		c.expectClosed()
	}

	// Reconnect with the token keeps the identity; the old connection is replaced.
	bob2, w3 := e.rejoin("demo", bob.token)
	if w3.UserID != bob.userID {
		t.Fatal("token rejoin changed the user id")
	}
	bob.expectClosed()
	bob2.send(protocol.TypePing, protocol.Envelope{})
	bob2.expect(protocol.TypePong, nil)

	// The same name with the password maps to the same user, too.
	_, w4 := e.join("demo", "bob", "pw", false)
	if w4.UserID != bob.userID {
		t.Fatal("name is not case-insensitive")
	}
}

func TestSessionCreatePassword(t *testing.T) {
	e := newEnv(t, session.Options{CreatePassword: "admin"})
	c := e.dial()
	c.send(protocol.TypeHello, protocol.Hello{Session: "demo", UserName: "A", Password: "pw", Create: true})
	var er protocol.Error
	c.expect(protocol.TypeError, &er)
	if er.Code != protocol.ErrAuthFailed {
		t.Fatalf("code = %s", er.Code)
	}
	c = e.dial()
	c.send(protocol.TypeHello, protocol.Hello{Session: "demo", UserName: "A", Password: "pw", Create: true, CreatePassword: "admin"})
	c.expect(protocol.TypeWelcome, nil)
}

func TestLockRace(t *testing.T) {
	e := newEnv(t, session.Options{})
	alice, _ := e.join("demo", "Alice", "pw", true)
	bob, _ := e.join("demo", "Bob", "pw", false)

	for round := 0; round < 25; round++ {
		obj := track(round)
		results := make([]protocol.LockResult, 2)
		var wg sync.WaitGroup
		start := make(chan struct{})
		for _, c := range []*client{alice, bob} {
			wg.Add(1)
			go func() {
				defer wg.Done()
				<-start
				c.send(protocol.TypeLockRequest, protocol.LockRequest{Objects: []protocol.ObjectRef{obj}})
			}()
		}
		close(start)
		wg.Wait()
		alice.expect(protocol.TypeLockResult, &results[0])
		bob.expect(protocol.TypeLockResult, &results[1])

		winners := 0
		for i, r := range results {
			if len(r.Granted) == 1 {
				winners++
				loser := results[1-i]
				if len(loser.Denied) != 1 || loser.Denied[0].Holder != []*client{alice, bob}[i].userID {
					t.Fatalf("round %d: loser result %+v", round, loser)
				}
			}
		}
		if winners != 1 {
			t.Fatalf("round %d: %d winners (%+v)", round, winners, results)
		}
	}
}

func TestOpFlow(t *testing.T) {
	e := newEnv(t, session.Options{})
	alice, _ := e.join("demo", "Alice", "pw", true)
	bob, _ := e.join("demo", "Bob", "pw", false)
	tr := track(1)

	// Without the lock the op is rejected.
	alice.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: "tx0", Ops: []protocol.Op{{
		OpID: "o0", Kind: "create", ObjectType: tr.Type, ObjectID: tr.ID, AfterHash: ptr(sha("v1")), AfterState: ptr("v1"),
	}}})
	var rej protocol.OpReject
	alice.expect(protocol.TypeOpReject, &rej)
	if rej.Reason != protocol.RejectLock {
		t.Fatalf("reject = %+v", rej)
	}

	if r := alice.lock(tr); len(r.Granted) != 1 {
		t.Fatalf("lock = %+v", r)
	}
	var lc protocol.LockChanged
	bob.expect(protocol.TypeLockChanged, &lc)
	if lc.Changes[0].Holder != alice.userID {
		t.Fatalf("lock.changed = %+v", lc)
	}

	ack := alice.create("tx1", tr, "v1")
	if len(ack.Seqs) != 1 || ack.Seqs[0] != 1 {
		t.Fatalf("ack = %+v", ack)
	}
	var bc protocol.OpBroadcast
	bob.expect(protocol.TypeOpBroadcast, &bc)
	if bc.Author != alice.userID || bc.Ops[0].Seq != 1 || bc.Ops[0].AfterState == nil || *bc.Ops[0].AfterState != "v1" {
		t.Fatalf("broadcast = %+v", bc)
	}
	alice.expectNone(protocol.TypeOpBroadcast, 100*time.Millisecond) // the author gets an ack, not a broadcast

	// Bob may not edit Alice's track.
	bob.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: "tx2", Ops: []protocol.Op{{
		OpID: "o2", Kind: "edit", ObjectType: tr.Type, ObjectID: tr.ID, BeforeHash: ptr(sha("v1")), AfterHash: ptr(sha("v2")), AfterState: ptr("v2"),
	}}})
	rej = protocol.OpReject{}
	bob.expect(protocol.TypeOpReject, &rej)
	if rej.Reason != protocol.RejectLock || rej.Conflicts[0].Holder != alice.userID {
		t.Fatalf("reject = %+v", rej)
	}

	// Stale before_hash is rejected and reports the current hash.
	alice.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: "tx3", Ops: []protocol.Op{{
		OpID: "o3", Kind: "edit", ObjectType: tr.Type, ObjectID: tr.ID, BeforeHash: ptr(sha("old")), AfterHash: ptr(sha("v2")), AfterState: ptr("v2"),
	}}})
	rej = protocol.OpReject{}
	alice.expect(protocol.TypeOpReject, &rej)
	if rej.Reason != protocol.RejectStale || *rej.Conflicts[0].CurrentHash != sha("v1") {
		t.Fatalf("reject = %+v", rej)
	}

	// Inline state that does not match its hash is invalid.
	alice.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: "tx4", Ops: []protocol.Op{{
		OpID: "o4", Kind: "edit", ObjectType: tr.Type, ObjectID: tr.ID, BeforeHash: ptr(sha("v1")), AfterHash: ptr(sha("v2")), AfterState: ptr("forged"),
	}}})
	rej = protocol.OpReject{}
	alice.expect(protocol.TypeOpReject, &rej)
	if rej.Reason != protocol.RejectInvalid {
		t.Fatalf("reject = %+v", rej)
	}

	// State not inline and not uploaded → missing_state; media likewise.
	// (Inline states of rejected submits may already be stored, so use a fresh state.)
	edit := protocol.OpSubmit{TxID: "tx5", Ops: []protocol.Op{{
		OpID: "o5", Kind: "edit", ObjectType: tr.Type, ObjectID: tr.ID, BeforeHash: ptr(sha("v1")), AfterHash: ptr(sha("v3")),
		MediaRefs: []string{sha("audio")},
	}}}
	alice.send(protocol.TypeOpSubmit, edit)
	rej = protocol.OpReject{}
	alice.expect(protocol.TypeOpReject, &rej)
	if rej.Reason != protocol.RejectMissingState || rej.Missing[0] != sha("v3") {
		t.Fatalf("reject = %+v", rej)
	}
	e.upload(t, alice.token, "v3")
	alice.send(protocol.TypeOpSubmit, edit)
	rej = protocol.OpReject{}
	alice.expect(protocol.TypeOpReject, &rej)
	if rej.Reason != protocol.RejectMissingMedia || rej.Missing[0] != sha("audio") {
		t.Fatalf("reject = %+v", rej)
	}
	e.upload(t, alice.token, "audio")
	alice.send(protocol.TypeOpSubmit, edit)
	alice.expect(protocol.TypeOpAck, &ack)
	if ack.Seqs[0] != 2 {
		t.Fatalf("ack = %+v", ack)
	}
	bc = protocol.OpBroadcast{}
	bob.expect(protocol.TypeOpBroadcast, &bc)
	if bc.Ops[0].AfterState != nil || bc.Ops[0].MediaRefs[0] != sha("audio") {
		t.Fatalf("broadcast = %+v", bc)
	}

	// Resubmitting the same transaction (e.g. after reconnect) is acknowledged again, not re-applied.
	alice.send(protocol.TypeOpSubmit, edit)
	var ack2 protocol.OpAck
	alice.expect(protocol.TypeOpAck, &ack2)
	if ack2.Seqs[0] != 2 {
		t.Fatalf("resubmit ack = %+v", ack2)
	}
	bob.expectNone(protocol.TypeOpBroadcast, 100*time.Millisecond)

	// Bob can download the state blob with his token.
	if got := e.download(t, bob.token, sha("v3")); got != "v3" {
		t.Fatalf("download = %q", got)
	}
}

func (e *testEnv) upload(t *testing.T, token, content string) {
	t.Helper()
	req, _ := http.NewRequest("PUT", e.srv.URL+"/blobs/"+sha(content), bytes.NewReader([]byte(content)))
	req.Header.Set("Authorization", "Bearer "+token)
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusCreated {
		t.Fatalf("upload status %d", resp.StatusCode)
	}
}

func (e *testEnv) download(t *testing.T, token, hash string) string {
	t.Helper()
	req, _ := http.NewRequest("GET", e.srv.URL+"/blobs/"+hash, nil)
	req.Header.Set("Authorization", "Bearer "+token)
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	b, _ := io.ReadAll(resp.Body)
	return string(b)
}

func TestReconnectSyncSince(t *testing.T) {
	e := newEnv(t, session.Options{SnapshotThreshold: 3})
	alice, _ := e.join("demo", "Alice", "pw", true)
	bob, _ := e.join("demo", "Bob", "pw", false)

	alice.lock(track(1), track(2), track(3), track(4), track(5))
	alice.create("tx1", track(1), "t1")
	bob.expect(protocol.TypeOpBroadcast, nil)
	lastSeq := int64(1)

	bob.conn.Close(websocket.StatusNormalClosure, "")
	alice.expect(protocol.TypeUserLeft, nil)

	alice.create("tx2", track(2), "t2")
	alice.create("tx3", track(3), "t3")

	// Close enough behind: the missed transactions are replayed.
	bob, w := e.rejoin("demo", bob.token)
	if w.Seq != 3 {
		t.Fatalf("welcome seq = %d", w.Seq)
	}
	bob.send(protocol.TypeSyncSince, protocol.SyncSince{LastSeq: lastSeq})
	var so protocol.SyncOps
	bob.expect(protocol.TypeSyncOps, &so)
	if so.Seq != 3 || len(so.Transactions) != 2 || so.Transactions[0].TxID != "tx2" || so.Transactions[1].Ops[0].Seq != 3 {
		t.Fatalf("sync.ops = %+v", so)
	}

	// Up to date: empty list.
	bob.send(protocol.TypeSyncSince, protocol.SyncSince{LastSeq: 3})
	bob.expect(protocol.TypeSyncOps, &so)
	if len(so.Transactions) != 0 {
		t.Fatalf("expected no transactions, got %+v", so)
	}

	// Too far behind (threshold 3): a snapshot of the materialized state.
	alice.create("tx4", track(4), "t4")
	alice.create("tx5", track(5), "t5")
	bob.send(protocol.TypeSyncSince, protocol.SyncSince{LastSeq: 0})
	var snap protocol.SyncSnapshot
	bob.expect(protocol.TypeSyncSnapshot, &snap)
	if snap.Seq != 5 || len(snap.Objects) != 5 || snap.Objects[0].Hash != sha("t1") {
		t.Fatalf("snapshot = %+v", snap)
	}

	// Client claims to be ahead of the server (e.g. server data was reset): snapshot.
	bob.send(protocol.TypeSyncSince, protocol.SyncSince{LastSeq: 99})
	bob.expect(protocol.TypeSyncSnapshot, &snap)
}

func TestHistoryAndState(t *testing.T) {
	e := newEnv(t, session.Options{})
	alice, _ := e.join("demo", "Alice", "pw", true)
	bob, _ := e.join("demo", "Bob", "pw", false)

	alice.lock(track(1))
	alice.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: "tx1", Label: "Add track", Ops: []protocol.Op{{
		OpID: "a1", Kind: "create", ObjectType: "track", ObjectID: track(1).ID,
		AfterHash: ptr(sha("v1")), AfterState: ptr("v1"),
	}}})
	alice.expect(protocol.TypeOpAck, nil)
	var bc protocol.OpBroadcast
	bob.expect(protocol.TypeOpBroadcast, &bc)
	if bc.Label != "Add track" {
		t.Fatalf("broadcast label = %q", bc.Label)
	}
	alice.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: "tx2", Label: "Volume", Ops: []protocol.Op{{
		OpID: "a2", Kind: "edit", ObjectType: "track", ObjectID: track(1).ID,
		BeforeHash: ptr(sha("v1")), AfterHash: ptr(sha("v2")), AfterState: ptr("v2"),
	}}})
	alice.expect(protocol.TypeOpAck, nil)
	bob.expect(protocol.TypeOpBroadcast, nil)

	// Bob cannot undo Alice's change (he would need her lock anyway; take it first).
	alice.send(protocol.TypeLockRelease, protocol.LockRelease{Objects: []protocol.ObjectRef{track(1)}})
	bob.expect(protocol.TypeLockChanged, nil)
	bob.lock(track(1))
	bob.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: "tx3", Ops: []protocol.Op{{
		OpID: "b1", Kind: "undo", ObjectType: "track", ObjectID: track(1).ID, RevertsOpID: ptr("a2"),
		BeforeHash: ptr(sha("v2")), AfterHash: ptr(sha("v1")),
	}}})
	var rej protocol.OpReject
	bob.expect(protocol.TypeOpReject, &rej)
	if rej.Reason != protocol.RejectInvalid {
		t.Fatalf("reject = %+v", rej)
	}

	bob.send(protocol.TypeHistoryReq, protocol.HistoryRequest{Limit: 1})
	var hr protocol.HistoryResult
	bob.expect(protocol.TypeHistoryRes, &hr)
	if !hr.More || len(hr.Transactions) != 1 || hr.Transactions[0].Label != "Volume" || hr.Transactions[0].Ops[0].AfterState != nil {
		t.Fatalf("history = %+v", hr)
	}
	bob.send(protocol.TypeHistoryReq, protocol.HistoryRequest{BeforeSeq: 2, Limit: 10})
	bob.expect(protocol.TypeHistoryRes, &hr)
	if hr.More || len(hr.Transactions) != 1 || hr.Transactions[0].TxID != "tx1" {
		t.Fatalf("older history = %+v", hr)
	}
	bob.send(protocol.TypeHistoryReq, protocol.HistoryRequest{Limit: 0})
	bob.expect(protocol.TypeError, nil)

	bob.send(protocol.TypeStateReq, protocol.StateRequest{Seq: 1})
	var st protocol.StateResult
	bob.expect(protocol.TypeStateRes, &st)
	if st.Seq != 1 || len(st.Objects) != 1 || st.Objects[0].Hash != sha("v1") {
		t.Fatalf("state = %+v", st)
	}
	bob.send(protocol.TypeStateReq, protocol.StateRequest{Seq: 3})
	bob.expect(protocol.TypeError, nil)
}

func TestHeartbeatTimeoutReleasesLocks(t *testing.T) {
	// The timeout must be long enough for Bob's reconnect below, also on slow CI
	// runners with the race detector.
	e := newEnv(t, session.Options{HeartbeatTimeout: time.Second})
	alice, _ := e.join("demo", "Alice", "pw", true)

	// Alice keeps pinging from the start, so only Bob can time out.
	stop := make(chan struct{})
	defer close(stop)
	go func() {
		tick := time.NewTicker(50 * time.Millisecond)
		defer tick.Stop()
		for {
			select {
			case <-stop:
				return
			case <-tick.C:
				alice.send(protocol.TypePing, protocol.Envelope{})
			}
		}
	}()

	bob, _ := e.join("demo", "Bob", "pw", false)
	bob.lock(track(1))
	alice.expect(protocol.TypeLockChanged, nil)

	// A quick reconnect keeps the lock.
	bob.conn.Close(websocket.StatusNormalClosure, "")
	bob, _ = e.rejoin("demo", bob.token)
	if r := alice.lock(track(1)); len(r.Denied) != 1 || r.Denied[0].Holder != bob.userID {
		t.Fatalf("lock after reconnect = %+v", r)
	}

	// Bob goes silent and is disconnected, his locks released.
	var lc protocol.LockChanged
	alice.expect(protocol.TypeLockChanged, &lc)
	if lc.Changes[0].Object != track(1) || lc.Changes[0].Holder != "" {
		t.Fatalf("lock.changed = %+v", lc)
	}
	bob.expectClosed()
	if r := alice.lock(track(1)); len(r.Granted) != 1 {
		t.Fatalf("lock after timeout = %+v", r)
	}
}

func TestLockTTLAndRelease(t *testing.T) {
	e := newEnv(t, session.Options{})
	alice, _ := e.join("demo", "Alice", "pw", true)
	bob, _ := e.join("demo", "Bob", "pw", false)
	tempo := protocol.ObjectRef{Type: "tempo", ID: "tempo"}

	alice.send(protocol.TypeLockRequest, protocol.LockRequest{Objects: []protocol.ObjectRef{tempo}, TTLms: 150})
	alice.expect(protocol.TypeLockResult, nil)
	bob.expect(protocol.TypeLockChanged, nil)
	var lc protocol.LockChanged
	bob.expect(protocol.TypeLockChanged, &lc) // expiry
	if lc.Changes[0].Object != tempo || lc.Changes[0].Holder != "" {
		t.Fatalf("expiry = %+v", lc)
	}

	alice.lock(track(7))
	bob.expect(protocol.TypeLockChanged, nil)
	alice.send(protocol.TypeLockRelease, protocol.LockRelease{Objects: []protocol.ObjectRef{track(7)}})
	bob.expect(protocol.TypeLockChanged, &lc)
	if lc.Changes[0].Holder != "" {
		t.Fatalf("release = %+v", lc)
	}

	// Atomic multi-lock: all or nothing.
	bob.lock(track(8))
	alice.send(protocol.TypeLockRequest, protocol.LockRequest{Objects: []protocol.ObjectRef{track(8), track(9)}, Atomic: true})
	var r protocol.LockResult
	alice.expect(protocol.TypeLockResult, &r)
	if len(r.Granted) != 0 || len(r.Denied) != 1 {
		t.Fatalf("atomic = %+v", r)
	}
}

func TestBadMessages(t *testing.T) {
	e := newEnv(t, session.Options{})
	alice, _ := e.join("demo", "Alice", "pw", true)
	var er protocol.Error

	alice.send("nonsense", protocol.Envelope{})
	alice.expect(protocol.TypeError, &er)
	if er.Code != protocol.ErrBadRequest {
		t.Fatalf("code = %s", er.Code)
	}
	alice.send(protocol.TypeLockRequest, protocol.LockRequest{Objects: []protocol.ObjectRef{{Type: "track", ID: "not-a-guid"}}})
	alice.expect(protocol.TypeError, &er)
	alice.send(protocol.TypePluginRequest, protocol.Envelope{})
	alice.expect(protocol.TypeError, &er)
	if er.Code != protocol.ErrBadRequest {
		t.Fatalf("code = %s", er.Code)
	}
	alice.send(protocol.TypeOpSubmit, protocol.OpSubmit{TxID: "x", Ops: []protocol.Op{{OpID: "1", Kind: "delete", ObjectType: "tempo", ObjectID: "tempo", BeforeHash: ptr(sha("a"))}}})
	var rej protocol.OpReject
	alice.expect(protocol.TypeOpReject, &rej)
	if rej.Reason != protocol.RejectInvalid {
		t.Fatalf("reason = %s", rej.Reason)
	}
	// Connection still usable.
	alice.send(protocol.TypePing, protocol.Envelope{})
	alice.expect(protocol.TypePong, nil)
}

// putPackage uploads data to /packages/{hash} with c's token.
func (e *testEnv) putPackage(c *client, data string) string {
	e.t.Helper()
	hash := sha(data)
	req, _ := http.NewRequest(http.MethodPut, e.srv.URL+"/packages/"+hash, strings.NewReader(data))
	req.Header.Set("Authorization", "Bearer "+c.token)
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		e.t.Fatal(err)
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusCreated {
		e.t.Fatalf("package upload: %d", resp.StatusCode)
	}
	return hash
}

func TestPluginTransfer(t *testing.T) {
	e := newEnv(t, session.Options{})
	alice, _ := e.join("demo", "Alice", "pw", true)
	bob, w := e.join("demo", "Bob", "pw", false)
	if len(w.Manifests) != 0 {
		t.Fatalf("manifests = %+v", w.Manifests)
	}
	var er protocol.Error

	// Manifests: broadcast to the others, and part of the welcome.
	alice.send(protocol.TypePluginManifest, protocol.PluginManifest{UserManifest: protocol.UserManifest{
		UserID: "spoofed", Platform: "macos", Arch: "arm64",
		Plugins: []protocol.PluginEntry{{Format: "VST3", Name: "Pro-Q 3 (FabFilter)", File: "Pro-Q 3.vst3", Version: "3.2"}},
	}})
	var pm protocol.PluginManifest
	bob.expect(protocol.TypePluginManifest, &pm)
	if pm.UserID != alice.userID || len(pm.Plugins) != 1 || pm.Platform != "macos" {
		t.Fatalf("manifest = %+v", pm)
	}
	alice.send(protocol.TypePluginManifest, protocol.PluginManifest{UserManifest: protocol.UserManifest{Platform: "macos"}})
	alice.expect(protocol.TypeError, &er) // arch missing
	carol, w := e.join("demo", "Carol", "pw", false)
	if len(w.Manifests) != 1 || w.Manifests[0].UserID != alice.userID || w.Manifests[0].Plugins[0].Version != "3.2" {
		t.Fatalf("welcome manifests = %+v", w.Manifests)
	}

	plugin := protocol.PluginEntry{Format: "VST3", Name: "Pro-Q 3 (FabFilter)"}
	// Bad requests.
	bob.send(protocol.TypePluginRequest, protocol.PluginRequest{RequestID: "r0", To: bob.userID, Plugin: plugin})
	bob.expect(protocol.TypeError, &er)
	bob.send(protocol.TypePluginRequest, protocol.PluginRequest{RequestID: "r0", To: "nobody", Plugin: plugin})
	bob.expect(protocol.TypeError, &er)
	if er.Code != protocol.ErrNotFound {
		t.Fatalf("code = %s", er.Code)
	}

	// Request -> offer -> received.
	bob.send(protocol.TypePluginRequest, protocol.PluginRequest{RequestID: "r1", To: alice.userID, Plugin: plugin})
	var pr protocol.PluginRequest
	alice.expect(protocol.TypePluginRequest, &pr)
	if pr.From != bob.userID || pr.RequestID != "r1" || pr.Plugin.Name != plugin.Name {
		t.Fatalf("request = %+v", pr)
	}
	bob.send(protocol.TypePluginRequest, protocol.PluginRequest{RequestID: "r1", To: alice.userID, Plugin: plugin})
	bob.expect(protocol.TypeError, &er) // id in use
	pkg := protocol.PluginPackage{Hash: sha("zip"), Size: 3, Format: "VST3", Name: plugin.Name, Platform: "macos", Arch: "arm64"}
	alice.send(protocol.TypePluginOffer, protocol.PluginOffer{RequestID: "r1", Package: pkg})
	alice.expect(protocol.TypeError, &er) // not uploaded yet
	e.putPackage(alice, "zip")
	carol.send(protocol.TypePluginOffer, protocol.PluginOffer{RequestID: "r1", Package: pkg})
	carol.expect(protocol.TypeError, &er) // not asked
	if er.Code != protocol.ErrNotFound {
		t.Fatalf("code = %s", er.Code)
	}
	alice.send(protocol.TypePluginOffer, protocol.PluginOffer{RequestID: "r1", Package: pkg})
	var po protocol.PluginOffer
	bob.expect(protocol.TypePluginOffer, &po)
	if po.From != alice.userID || po.Package.Hash != pkg.Hash {
		t.Fatalf("offer = %+v", po)
	}
	carol.expectNone(protocol.TypePluginOffer, 50*time.Millisecond)

	req, _ := http.NewRequest(http.MethodGet, e.srv.URL+"/packages/"+pkg.Hash, nil)
	req.Header.Set("Authorization", "Bearer "+bob.token)
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	body, _ := io.ReadAll(resp.Body)
	resp.Body.Close()
	if string(body) != "zip" {
		t.Fatalf("download = %q", body)
	}
	alice.send(protocol.TypePluginReceived, protocol.PluginReceived{RequestID: "r1"})
	alice.expect(protocol.TypeError, &er) // only the requester confirms
	bob.send(protocol.TypePluginReceived, protocol.PluginReceived{RequestID: "r1"})
	var rc protocol.PluginReceived
	alice.expect(protocol.TypePluginReceived, &rc)
	if rc.From != bob.userID || e.packages.Has("demo", pkg.Hash) {
		t.Fatalf("received = %+v, package kept = %v", rc, e.packages.Has("demo", pkg.Hash))
	}

	// Declines go to the other side; a discarded offer deletes its package.
	bob.send(protocol.TypePluginRequest, protocol.PluginRequest{RequestID: "r2", To: alice.userID, Plugin: plugin})
	alice.expect(protocol.TypePluginRequest, nil)
	alice.send(protocol.TypePluginDecline, protocol.PluginDecline{RequestID: "r2", Reason: "license"})
	var pd protocol.PluginDecline
	bob.expect(protocol.TypePluginDecline, &pd)
	if pd.From != alice.userID || pd.Reason != "license" {
		t.Fatalf("decline = %+v", pd)
	}
	bob.send(protocol.TypePluginRequest, protocol.PluginRequest{RequestID: "r3", To: alice.userID, Plugin: plugin})
	alice.expect(protocol.TypePluginRequest, nil)
	e.putPackage(alice, "zip")
	alice.send(protocol.TypePluginOffer, protocol.PluginOffer{RequestID: "r3", Package: pkg})
	bob.expect(protocol.TypePluginOffer, nil)
	bob.send(protocol.TypePluginDecline, protocol.PluginDecline{RequestID: "r3"})
	alice.expect(protocol.TypePluginDecline, &pd)
	if pd.From != bob.userID || e.packages.Has("demo", pkg.Hash) {
		t.Fatalf("discard = %+v", pd)
	}
	bob.send(protocol.TypePluginDecline, protocol.PluginDecline{RequestID: "r3"})
	bob.expect(protocol.TypeError, &er)
}

func TestPluginRequestsExpire(t *testing.T) {
	e := newEnv(t, session.Options{PluginTTL: 100 * time.Millisecond})
	alice, _ := e.join("demo", "Alice", "pw", true)
	bob, _ := e.join("demo", "Bob", "pw", false)
	bob.send(protocol.TypePluginRequest, protocol.PluginRequest{RequestID: "r1", To: alice.userID, Plugin: protocol.PluginEntry{Format: "JS", Name: "x"}})
	alice.expect(protocol.TypePluginRequest, nil)
	hash := e.putPackage(alice, "jsfx")
	alice.send(protocol.TypePluginOffer, protocol.PluginOffer{RequestID: "r1", Package: protocol.PluginPackage{Hash: hash, Size: 4, Format: "JS", Name: "x", Platform: "any", Arch: "any"}})
	bob.expect(protocol.TypePluginOffer, nil)
	deadline := time.Now().Add(waitFor)
	for e.packages.Has("demo", hash) && time.Now().Before(deadline) {
		time.Sleep(20 * time.Millisecond)
	}
	if e.packages.Has("demo", hash) {
		t.Fatal("package of an expired request kept")
	}
	var er protocol.Error
	bob.send(protocol.TypePluginReceived, protocol.PluginReceived{RequestID: "r1"})
	bob.expect(protocol.TypeError, &er)
	if er.Code != protocol.ErrNotFound {
		t.Fatalf("code = %s", er.Code)
	}
}
