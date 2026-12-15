package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"io"
	"net/http"
	"testing"
	"time"

	"github.com/coder/websocket"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

// startServer runs the real server (as main would) and returns its address and a stop function.
func startServer(t *testing.T, dataDir string) (string, func()) {
	t.Helper()
	ctx, cancel := context.WithCancel(context.Background())
	addrCh := make(chan string, 1)
	errCh := make(chan error, 1)
	go func() {
		errCh <- run(ctx, []string{"-listen", "127.0.0.1:0", "-data-dir", dataDir, "-log-level", "error"},
			func(string) string { return "" }, func(a string) { addrCh <- a })
	}()
	select {
	case addr := <-addrCh:
		return addr, func() {
			cancel()
			if err := <-errCh; err != nil {
				t.Errorf("run: %v", err)
			}
		}
	case err := <-errCh:
		cancel()
		t.Fatalf("server did not start: %v", err)
		return "", nil
	}
}

type wsClient struct {
	t    *testing.T
	conn *websocket.Conn
}

func dial(t *testing.T, addr string) *wsClient {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	conn, _, err := websocket.Dial(ctx, "ws://"+addr+"/ws", nil)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { conn.CloseNow() })
	return &wsClient{t: t, conn: conn}
}

func (c *wsClient) send(v map[string]any) {
	c.t.Helper()
	v["v"] = protocol.Version
	b, _ := json.Marshal(v)
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	if err := c.conn.Write(ctx, websocket.MessageText, b); err != nil {
		c.t.Fatal(err)
	}
}

func (c *wsClient) expect(typ string, out any) {
	c.t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	for {
		_, b, err := c.conn.Read(ctx)
		if err != nil {
			c.t.Fatalf("waiting for %s: %v", typ, err)
		}
		var e protocol.Envelope
		json.Unmarshal(b, &e)
		if e.Type == typ {
			if err := json.Unmarshal(b, out); err != nil {
				c.t.Fatal(err)
			}
			return
		}
	}
}

func TestServerEndToEndAndRestart(t *testing.T) {
	dataDir := t.TempDir()
	addr, stop := startServer(t, dataDir)

	resp, err := http.Get("http://" + addr + "/healthz")
	if err != nil || resp.StatusCode != 200 {
		t.Fatalf("healthz: %v %v", resp, err)
	}
	resp.Body.Close()

	state := "<TRACK\n  NAME Drums\n>"
	sum := sha256.Sum256([]byte(state))
	hash := hex.EncodeToString(sum[:])
	trackID := "{0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0}"

	c := dial(t, addr)
	c.send(map[string]any{"type": "hello", "id": "1", "session": "demo", "user_name": "Alice", "password": "pw", "create": true})
	var w protocol.Welcome
	c.expect("welcome", &w)
	c.send(map[string]any{"type": "lock.request", "id": "2", "objects": []map[string]string{{"type": "track", "id": trackID}}})
	var lr protocol.LockResult
	c.expect("lock.result", &lr)
	c.send(map[string]any{"type": "op.submit", "id": "3", "tx_id": "tx1", "ops": []map[string]any{{
		"op_id": "op1", "kind": "create", "object_type": "track", "object_id": trackID,
		"before_hash": nil, "after_hash": hash, "after_state": state,
	}}})
	var ack protocol.OpAck
	c.expect("op.ack", &ack)
	if len(ack.Seqs) != 1 || ack.Seqs[0] != 1 {
		t.Fatalf("ack = %+v", ack)
	}

	req, _ := http.NewRequest("GET", "http://"+addr+"/blobs/"+hash, nil)
	req.Header.Set("Authorization", "Bearer "+w.Token)
	resp, err = http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	body, _ := io.ReadAll(resp.Body)
	resp.Body.Close()
	if string(body) != state {
		t.Fatalf("blob = %q", body)
	}

	stop()

	// After a restart the session, log and blobs are still there.
	addr, stop = startServer(t, dataDir)
	defer stop()
	c = dial(t, addr)
	c.send(map[string]any{"type": "hello", "id": "1", "session": "demo", "user_name": "alice", "password": "pw"})
	var w2 protocol.Welcome
	c.expect("welcome", &w2)
	if w2.Seq != 1 || w2.UserID != w.UserID {
		t.Fatalf("after restart: seq=%d user=%s (was %s)", w2.Seq, w2.UserID, w.UserID)
	}
	c.send(map[string]any{"type": "sync.since", "id": "2", "last_seq": -1})
	var snap protocol.SyncSnapshot
	c.expect("sync.snapshot", &snap)
	if len(snap.Objects) != 1 || snap.Objects[0].Hash != hash {
		t.Fatalf("snapshot = %+v", snap)
	}
}
