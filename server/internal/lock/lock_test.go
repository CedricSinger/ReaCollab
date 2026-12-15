package lock

import (
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

var (
	trackA = protocol.ObjectRef{Type: "track", ID: "{00000000-0000-0000-0000-00000000000A}"}
	trackB = protocol.ObjectRef{Type: "track", ID: "{00000000-0000-0000-0000-00000000000B}"}
	tempo  = protocol.ObjectRef{Type: "tempo", ID: "tempo"}
)

type fakeClock struct{ t time.Time }

func (c *fakeClock) now() time.Time          { return c.t }
func (c *fakeClock) advance(d time.Duration) { c.t = c.t.Add(d) }

func TestAcquireAndDeny(t *testing.T) {
	tab := New(nil)
	g, d := tab.Acquire("alice", []protocol.ObjectRef{trackA}, 0, false)
	if len(g) != 1 || len(d) != 0 {
		t.Fatalf("alice: granted=%v denied=%v", g, d)
	}
	g, d = tab.Acquire("bob", []protocol.ObjectRef{trackA, trackB}, 0, false)
	if len(g) != 1 || g[0] != trackB || len(d) != 1 || d[0].Holder != "alice" {
		t.Fatalf("bob: granted=%v denied=%v", g, d)
	}
	// Re-acquiring own lock is fine.
	if g, _ := tab.Acquire("alice", []protocol.ObjectRef{trackA}, 0, false); len(g) != 1 {
		t.Fatal("re-acquire denied")
	}
}

func TestAtomicAllOrNothing(t *testing.T) {
	tab := New(nil)
	tab.Acquire("alice", []protocol.ObjectRef{trackA}, 0, false)
	g, d := tab.Acquire("bob", []protocol.ObjectRef{trackA, trackB}, 0, true)
	if len(g) != 0 || len(d) != 1 {
		t.Fatalf("granted=%v denied=%v", g, d)
	}
	if _, held := tab.Holder(trackB); held {
		t.Fatal("trackB must not be locked after atomic denial")
	}
}

func TestRelease(t *testing.T) {
	tab := New(nil)
	tab.Acquire("alice", []protocol.ObjectRef{trackA, trackB}, 0, false)
	if r := tab.Release("bob", []protocol.ObjectRef{trackA}); len(r) != 0 {
		t.Fatal("bob released alice's lock")
	}
	if r := tab.Release("alice", []protocol.ObjectRef{trackA}); len(r) != 1 {
		t.Fatal("release failed")
	}
	if r := tab.ReleaseAll("alice"); len(r) != 1 || r[0] != trackB {
		t.Fatalf("ReleaseAll = %v", r)
	}
	if len(tab.Snapshot()) != 0 {
		t.Fatal("table not empty")
	}
}

func TestTTLExpiryAndRenew(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	tab := New(clk.now)
	tab.Acquire("alice", []protocol.ObjectRef{tempo}, 2*time.Second, false)

	clk.advance(1500 * time.Millisecond)
	tab.Renew("alice", tempo)
	clk.advance(1500 * time.Millisecond)
	if !tab.HeldBy("alice", tempo) {
		t.Fatal("renewed lock expired too early")
	}
	clk.advance(600 * time.Millisecond)
	if tab.HeldBy("alice", tempo) {
		t.Fatal("lock should have expired")
	}
	if g, _ := tab.Acquire("bob", []protocol.ObjectRef{tempo}, time.Second, false); len(g) != 1 {
		t.Fatal("bob should get the expired lock")
	}
	clk.advance(2 * time.Second)
	if exp := tab.Expire(); len(exp) != 1 || exp[0].Holder != "bob" {
		t.Fatalf("Expire = %v", exp)
	}
}

func TestConcurrentRequestsExactlyOneWins(t *testing.T) {
	for round := 0; round < 200; round++ {
		tab := New(nil)
		var wins atomic.Int32
		var wg sync.WaitGroup
		start := make(chan struct{})
		for i := 0; i < 8; i++ {
			wg.Add(1)
			go func(holder string) {
				defer wg.Done()
				<-start
				if g, _ := tab.Acquire(holder, []protocol.ObjectRef{trackA}, 0, false); len(g) == 1 {
					wins.Add(1)
				}
			}(string(rune('a' + i)))
		}
		close(start)
		wg.Wait()
		if wins.Load() != 1 {
			t.Fatalf("round %d: %d winners", round, wins.Load())
		}
	}
}
