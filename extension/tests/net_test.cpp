// Integration test against a running reacollab-server:
//   REACOLLAB_TEST_SERVER=127.0.0.1:8740 reacollab_net_test
// Exits with 77 (skipped) when the variable is not set.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <string>
#include <thread>

#include "core/session_client.h"
#include "core/sync_engine.h"
#include "core/url.h"
#include "fake_project.h"
#include "net/blob_client.h"
#include "net/ws_transport.h"

using namespace reacollab;
using proto::ObjectRef;

namespace {

int g_failures = 0;
#define EXPECT(expr)                                                                   \
  do {                                                                                 \
    if (!(expr)) {                                                                     \
      std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #expr);   \
      ++g_failures;                                                                    \
    }                                                                                  \
  } while (0)

double Now() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct Peer {
  net::WsTransport transport;
  SessionClient client;
  explicit Peer(SessionClient::Timing t) : client(transport, Now, t) {}
  void Pump() {
    transport.Poll(client);
    client.Tick();
  }
};

// Pumps all peers until cond() holds or the timeout expires.
bool WaitFor(std::initializer_list<Peer*> peers, const std::function<bool()>& cond, double timeout = 5) {
  const double end = Now() + timeout;
  while (Now() < end) {
    for (Peer* p : peers) p->Pump();
    if (cond()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

// A peer with a project: object sync over the real WebSocket and blob HTTP endpoints.
struct SyncPeer {
  net::WsTransport transport;
  SessionClient client;
  FakeProject project;
  net::BlobClient blobs;
  SyncEngine engine;
  std::string httpBase;
  std::string token;

  SyncPeer(SessionClient::Timing t, SyncEngine::Timing st, std::string http)
      : client(transport, Now, t), engine(client, project, blobs, Now, st), httpBase(std::move(http)) {
    client.SetListener(&engine);
  }
  void Pump() {
    transport.Poll(client);
    if (client.Token() != token) {
      token = client.Token();
      blobs.Configure(httpBase, token);
    }
    blobs.Poll(engine);
    client.Tick();
    engine.Tick();
  }
  bool Settled() const {
    return engine.GetPhase() == SyncEngine::Phase::Ready && !engine.Busy() && engine.PendingIncoming() == 0;
  }
};

bool WaitSync(std::initializer_list<SyncPeer*> peers, const std::function<bool()>& cond, double timeout = 8) {
  const double end = Now() + timeout;
  while (Now() < end) {
    for (SyncPeer* p : peers) p->Pump();
    if (cond()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

void SyncScenario(const ServerUrl& url, const std::string& session) {
  const std::string kA = "{00000000-0000-0000-0000-0000000000A1}";
  const std::string kB = "{00000000-0000-0000-0000-0000000000B1}";
  const std::string kC = "{00000000-0000-0000-0000-0000000000C1}";
  const std::string kD = "{00000000-0000-0000-0000-0000000000D1}";
  SessionClient::Timing timing;
  timing.releaseGrace = 0.3;
  SyncEngine::Timing st;
  st.debounce = 0.05;
  st.inlineLimit = 64 * 1024;  // bigger states go through PUT /blobs
  SyncPeer alice(timing, st, url.http), bob(timing, st, url.http);
  alice.project.tracks = {{kA, 1, "TRACK A v1\n"}, {kB, -1, "TRACK B v1\n"}};
  bob.project.tracks = {{kC, 0, "TRACK C bob's own\n"}};

  // The host publishes; the second user joins and gets the host's project.
  alice.client.Connect({url.ws, session, "Alice", "pw", "", /*create=*/true});
  EXPECT(WaitSync({&alice}, [&] { return alice.Settled() && alice.engine.Seq() >= 6; }));
  bob.client.Connect({url.ws, session, "Bob", "pw"});
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.Settled(); }));
  EXPECT(bob.project.tracks.size() == 2);
  EXPECT(bob.project.State(kA) == "TRACK A v1\n");
  EXPECT(bob.project.State(kB) == "TRACK B v1\n");
  EXPECT(bob.project.tracks.size() == 2 && bob.project.tracks[0].depth == 1);
  EXPECT(bob.project.Find(kC) == bob.project.tracks.end());

  // Alice edits a track; Bob gets it.
  alice.project.Edit(kA, "TRACK A v2\n");
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.project.State(kA) == "TRACK A v2\n"; }));

  // Bob takes track B and edits it.
  bob.client.SetSelectedTracks({kB});
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.client.LockHolder(ObjectRef::Track(kB)) == bob.client.UserId(); }));
  bob.project.Edit(kB, "TRACK B by Bob\n");
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.project.State(kB) == "TRACK B by Bob\n"; }));

  // Alice changes Bob's track: undone on her side, Bob keeps his version.
  alice.project.Edit(kB, "TRACK B overwritten by Alice\n");
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.project.State(kB) == "TRACK B by Bob\n" && alice.Settled(); }));
  EXPECT(bob.project.State(kB) == "TRACK B by Bob\n");
  bool told = false;
  for (const auto& n : alice.client.Notices())
    if (n.text.find("Undid your change") != std::string::npos) told = true;
  EXPECT(told);

  // Bob adds a track; it appears at the same place for Alice.
  bob.project.AddTrack(kD, "TRACK D new\n");
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.project.State(kD) == "TRACK D new\n"; }));
  EXPECT(alice.project.tracks.size() == 3 && alice.project.tracks[2].guid == kD);

  // A big state is uploaded first and downloaded by the receiver (not inline).
  const std::string big = "TRACK A big\n" + std::string(300 * 1024, 'x') + "\n";
  alice.project.Edit(kA, big);
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.project.State(kA) == big; }, 15));

  // Bob deletes his track D.
  bob.project.RemoveTrack(kD);
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.project.Find(kD) == alice.project.tracks.end(); }));

  // Bob plays: Alice's change waits until he stops, his own edits still go out (M4).
  bob.engine.SetTransport(true, false);
  alice.project.Edit(kA, "TRACK A while Bob plays\n");
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.Settled() && bob.engine.PendingChanges() == 1; }));
  bob.project.Edit(kB, "TRACK B while Bob plays\n");  // he still holds B
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.project.State(kB) == "TRACK B while Bob plays\n"; }));
  EXPECT(bob.project.State(kA) == big);  // still held back
  bob.engine.SetTransport(false, false);
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.Settled() && bob.project.State(kA) == "TRACK A while Bob plays\n"; }));
  EXPECT(alice.engine.Seq() == bob.engine.Seq());

  // Reconnect: Bob misses a change while offline and catches up.
  bob.client.Disconnect();
  bob.client.Connect({url.ws, session, "Bob", "pw"});
  alice.project.Edit(kA, "TRACK A while Bob reconnects\n");
  EXPECT(WaitSync({&alice, &bob}, [&] {
    return bob.Settled() && bob.project.State(kA) == "TRACK A while Bob reconnects\n";
  }));
  EXPECT(alice.engine.Seq() == bob.engine.Seq());

  bob.client.Disconnect();
  alice.client.Disconnect();
}

}  // namespace

int main() {
  const char* server = std::getenv("REACOLLAB_TEST_SERVER");
  if (!server || !*server) {
    std::printf("REACOLLAB_TEST_SERVER not set: skipping\n");
    return 77;
  }
  const auto url = NormalizeServerUrl(server);
  if (!url) {
    std::fprintf(stderr, "invalid REACOLLAB_TEST_SERVER\n");
    return 2;
  }
  std::mt19937 rng(std::random_device{}());
  const std::string session = "nettest-" + std::to_string(rng() % 1000000);
  const std::string track = "{00000000-0000-0000-0000-000000000042}";
  const ObjectRef ref = ObjectRef::Track(track);

  SessionClient::Timing timing;
  timing.releaseGrace = 0.2;
  Peer alice(timing), bob(timing);

  // Wrong password for a session that does not exist yet -> failure, no retry.
  bob.client.Connect({url->ws, session, "Bob", "pw"});
  EXPECT(WaitFor({&bob}, [&] { return bob.client.State() == ConnState::Failed; }));

  alice.client.Connect({url->ws, session, "Alice", "pw", "", /*create=*/true});
  EXPECT(WaitFor({&alice}, [&] { return alice.client.State() == ConnState::Connected; }));
  bob.client.Connect({url->ws, session, "Bob", "pw"});
  EXPECT(WaitFor({&alice, &bob}, [&] {
    const auto* b = alice.client.FindUser(bob.client.UserId());
    return bob.client.State() == ConnState::Connected && b && b->online;
  }));

  const std::string bobId = bob.client.UserId();

  // Both select the same track: Alice first.
  alice.client.SetSelectedTracks({track});
  EXPECT(WaitFor({&alice, &bob}, [&] { return alice.client.HoldsLock(ref) && bob.client.LockHolder(ref); }));
  bob.client.SetSelectedTracks({track});
  EXPECT(WaitFor({&alice, &bob}, [&] { return !bob.client.IsLockPending(ref) && !bob.client.Notices().empty(); }));
  EXPECT(!bob.client.HoldsLock(ref));
  EXPECT(bob.client.LockHolder(ref) == alice.client.UserId());
  EXPECT(!bob.client.Notices().empty() && bob.client.Notices().back().holderName == "Alice");

  // Alice deselects: after the grace period Bob gets the lock automatically.
  alice.client.SetSelectedTracks({});
  EXPECT(WaitFor({&alice, &bob}, [&] { return bob.client.HoldsLock(ref); }));
  EXPECT(WaitFor({&alice, &bob}, [&] { return alice.client.LockHolder(ref) == bob.client.UserId(); }));

  // Presence reaches the other side.
  alice.client.SetPresence({"playing", 12.5, {}});
  EXPECT(WaitFor({&alice, &bob}, [&] {
    const auto* a = bob.client.FindUser(alice.client.UserId());
    return a && a->presence && a->presence->playState == "playing";
  }));

  // Bob disconnects cleanly: his lock is released right away and Alice sees him offline.
  bob.client.Disconnect();
  EXPECT(WaitFor({&alice}, [&] {
    const auto* b = alice.client.FindUser(bobId);
    return !alice.client.LockHolder(ref) && b && !b->online;
  }));

  alice.client.Disconnect();

  SyncScenario(*url, session + "-sync");

  std::printf("%s\n", g_failures == 0 ? "net test passed" : "net test FAILED");
  return g_failures == 0 ? 0 : 1;
}
