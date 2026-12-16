// Integration test against a running reacollab-server:
//   REACOLLAB_TEST_SERVER=127.0.0.1:8740 reacollab_net_test
// Exits with 77 (skipped) when the variable is not set.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <thread>

#include "core/session_client.h"
#include "core/sync_engine.h"
#include "core/url.h"
#include "fake_project.h"
#include <ixwebsocket/IXHttpClient.h>

#include "core/sha256.h"
#include "net/blob_client.h"
#include "net/media_library.h"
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
  net::MediaLibrary* media = nullptr;
  std::string session;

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
    if (media) {
      media->Configure(httpBase, token, session);
      media->Poll(engine);
    }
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

bool Told(const SyncPeer& p, const std::string& part) {
  for (const auto& n : p.client.Notices())
    if (n.text.find(part) != std::string::npos) return true;
  return false;
}

// M6: shared history, collab undo/redo and restore against the real server.
void HistoryScenario(const ServerUrl& url, const std::string& session) {
  const std::string kA = "{00000000-0000-0000-0000-0000000000A2}";
  const std::string kB = "{00000000-0000-0000-0000-0000000000B2}";
  SessionClient::Timing timing;
  timing.releaseGrace = 0.3;
  SyncEngine::Timing st;
  st.debounce = 0.05;
  SyncPeer alice(timing, st, url.http), bob(timing, st, url.http);
  alice.project.tracks = {{kA, 0, "TRACK A v1\n"}, {kB, 0, "TRACK B v1\n"}};

  alice.client.Connect({url.ws, session, "Alice", "pw", "", /*create=*/true});
  EXPECT(WaitSync({&alice}, [&] { return alice.Settled() && alice.engine.Seq() >= 6; }));
  const int64_t published = alice.engine.Seq();
  bob.client.Connect({url.ws, session, "Bob", "pw"});
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.Settled() && bob.project.State(kA) == "TRACK A v1\n"; }));

  // Alice edits A twice (two steps: the second comes after the group window... same label
  // and objects within 3 s would be one step, so the labels differ).
  alice.project.undoLabel = "Volume A";
  alice.project.Edit(kA, "TRACK A v2\n");
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.project.State(kA) == "TRACK A v2\n" && alice.Settled(); }));
  alice.project.undoLabel = "Pan A";
  alice.project.Edit(kA, "TRACK A v3\n");
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.project.State(kA) == "TRACK A v3\n" && alice.Settled(); }));
  EXPECT(alice.engine.NextUndoLabel() == std::optional<std::string>("Pan A"));
  EXPECT(!bob.engine.NextUndoLabel());  // Bob has no changes of his own

  // Undo twice, redo once: everyone follows.
  alice.engine.Undo();
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.project.State(kA) == "TRACK A v2\n" && alice.Settled(); }));
  alice.engine.Undo();
  EXPECT(WaitSync({&alice, &bob}, [&] {
    return bob.project.State(kA) == "TRACK A v1\n" && alice.Settled() && !alice.engine.RevertInProgress();
  }));
  EXPECT(alice.project.State(kA) == "TRACK A v1\n");
  EXPECT(alice.engine.NextRedoLabel() == std::optional<std::string>("Volume A"));
  alice.engine.Redo();
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.project.State(kA) == "TRACK A v2\n" && alice.Settled(); }));
  EXPECT(bob.engine.History().Rows().size() == alice.engine.History().Rows().size());

  // Bob changes A: Alice's undo is refused and says why.
  bob.client.SetSelectedTracks({kA});
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.client.HoldsLock(ObjectRef::Track(kA)); }));
  bob.project.undoLabel = "Bob's edit";
  bob.project.Edit(kA, "TRACK A by Bob\n");
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.project.State(kA) == "TRACK A by Bob\n" && bob.Settled(); }));
  alice.engine.Undo();
  EXPECT(WaitSync({&alice, &bob}, [&] { return Told(alice, "Bob changed"); }));
  EXPECT(alice.project.State(kA) == "TRACK A by Bob\n");

  // Restore to right after publishing: Bob lets go of A first.
  bob.client.SetSelectedTracks({});
  EXPECT(WaitSync({&alice, &bob}, [&] { return !alice.client.LockHolder(ObjectRef::Track(kA)); }));
  alice.engine.RestoreTo(published, "Published");
  EXPECT(WaitSync({&alice, &bob}, [&] {
    return bob.project.State(kA) == "TRACK A v1\n" && alice.Settled() && !alice.engine.RevertInProgress();
  }));
  EXPECT(alice.project.State(kA) == "TRACK A v1\n");
  EXPECT(alice.engine.NextUndoLabel() == std::optional<std::string>("Restore to #" + std::to_string(published) +
                                                                     " (Published)"));

  // A new client loads the history (with labels) from the server.
  SyncPeer carol(timing, st, url.http);
  carol.client.Connect({url.ws, session, "Carol", "pw"});
  EXPECT(WaitSync({&alice, &carol}, [&] { return carol.Settled() && !carol.engine.HistoryLoading() &&
                                                 carol.engine.History().Size() > 0; }));
  const auto& rows = carol.engine.History().Rows();
  EXPECT(rows.size() == alice.engine.History().Rows().size());
  bool sawUndo = false, sawPan = false;
  for (const auto& r : rows) {
    if (r.kind == history::TxKind::Undo) sawUndo = true;
    if (r.label == "Pan A") sawPan = true;
  }
  EXPECT(sawUndo && sawPan);
  // Alice's stacks look the same from Carol's side.
  EXPECT(carol.engine.History().NextUndo(alice.client.UserId()) &&
         carol.engine.History().NextUndo(alice.client.UserId())->label == alice.engine.NextUndoLabel());

  carol.client.Disconnect();
  bob.client.Disconnect();
  alice.client.Disconnect();
}

std::string RandomBytes(size_t n, uint32_t seed) {
  std::mt19937 rng(seed);
  std::string s(n, '\0');
  for (auto& c : s) c = char(rng());
  return s;
}

void WriteFile(const std::filesystem::path& p, const std::string& data) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << data;
}

std::string ReadFile(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}

std::string AudioState(const std::string& name, const media::Ref& r) {
  return "TRACK " + name + "\n<ITEM\n<SOURCE WAVE\nFILE \"" + media::FormatRef(r) + "\"\n>\n>\n";
}

// Media (M5): hashing, piecewise and resumed uploads, downloads into the session folder.
void MediaScenario(const ServerUrl& url, const std::string& session) {
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() / ("reacollab-media-" + session);
  fs::remove_all(tmp);
  const std::string kA = "{00000000-0000-0000-0000-0000000000A2}";
  const std::string kB = "{00000000-0000-0000-0000-0000000000B2}";
  SessionClient::Timing timing;
  SyncEngine::Timing st;
  st.debounce = 0.05;
  SyncPeer alice(timing, st, url.http), bob(timing, st, url.http);
  net::MediaLibrary aliceMedia, bobMedia;
  aliceMedia.SetRoot((tmp / "alice").string());
  bobMedia.SetRoot((tmp / "bob").string());
  aliceMedia.SetPieceSize(1 << 20);  // several pieces per file
  for (auto [p, m] : {std::pair{&alice, &aliceMedia}, std::pair{&bob, &bobMedia}}) {
    p->media = m;
    p->session = session;
    p->engine.SetMedia(m);
  }
  alice.project.tracks = {{kA, 0, "TRACK A\n"}};
  alice.client.Connect({url.ws, session, "Alice", "pw", "", /*create=*/true});
  EXPECT(WaitSync({&alice}, [&] { return alice.Settled() && alice.engine.Seq() >= 5; }));
  bob.client.Connect({url.ws, session, "Bob", "pw"});
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.Settled(); }));

  // Alice's recording: hashed in the background, then referenced by its content.
  const std::string take = RandomBytes(3 * (1 << 20) + 123, 1);
  const fs::path takePath = tmp / "alice" / "Audio" / "take 1.wav";
  WriteFile(takePath, take);
  bool pending = false;
  EXPECT(!aliceMedia.RefForPath(takePath.string(), pending) && pending);
  std::optional<media::Ref> ref;
  EXPECT(WaitSync({&alice}, [&] { return (ref = aliceMedia.RefForPath(takePath.string(), pending)).has_value(); }));
  EXPECT(ref && ref->hash == Sha256Hex(take) && ref->fileName == "take 1.wav");
  EXPECT(!aliceMedia.RefForPath((tmp / "nope.wav").string(), pending) && !pending);
  if (!ref) return;

  alice.project.Edit(kA, AudioState("A", *ref));
  const fs::path bobCopy = tmp / "bob" / session / "media" / ref->hash / "take 1.wav";
  EXPECT(WaitSync({&alice, &bob}, [&] {
    return bob.project.State(kA) == AudioState("A", *ref) && bob.engine.MediaDownloads() == 0 && bob.Settled();
  }, 20));
  EXPECT(ReadFile(bobCopy) == take);
  EXPECT(bobMedia.HasLocal(ref->hash));
  EXPECT(bobMedia.LocalPath(*ref) == bobCopy.string());
  EXPECT(aliceMedia.LocalPath(*ref) == takePath.string());  // the host keeps using the original
  // Alice deletes her file: the reference stays (Bob still has it), it does not become a path.
  {
    const std::string keep = ReadFile(takePath);
    fs::remove(takePath);
    pending = true;
    EXPECT(aliceMedia.RefForPath(takePath.string(), pending) == ref && !pending);
    WriteFile(takePath, keep);
  }

  // A second file whose upload was interrupted after the first piece, and whose download
  // was interrupted, too: both continue where they stopped.
  const std::string second = RandomBytes(2 * (1 << 20) + 7, 2);
  const fs::path secondPath = tmp / "alice" / "Audio" / "second.wav";
  WriteFile(secondPath, second);
  const std::string h2 = Sha256Hex(second);
  {
    ix::HttpClient http(false);
    auto args = http.createRequest(url.http + "/blobs/" + h2, ix::HttpClient::kPut);
    args->extraHeaders["Authorization"] = "Bearer " + alice.client.Token();
    args->extraHeaders["Content-Range"] = "bytes 0-999999/" + std::to_string(second.size());
    args->compress = false;
    auto r = http.request(url.http + "/blobs/" + h2, ix::HttpClient::kPut, second.substr(0, 1000000), args);
    EXPECT(r && r->statusCode == 202);
  }
  const fs::path secondCopy = tmp / "bob" / session / "media" / h2 / "second.wav";
  WriteFile(secondCopy.string() + ".part", second.substr(0, 500000));
  std::optional<media::Ref> ref2;
  EXPECT(WaitSync({&alice}, [&] { return (ref2 = aliceMedia.RefForPath(secondPath.string(), pending)).has_value(); }));
  if (!ref2) return;
  bob.client.SetSelectedTracks({kB});  // unrelated; Bob stays busy elsewhere
  alice.project.Edit(kA, AudioState("A", *ref) + AudioState("A2", *ref2));
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.engine.MediaDownloads() == 0 && bob.project.State(kA).find(h2) != std::string::npos && bob.Settled(); }, 20));
  EXPECT(ReadFile(secondCopy) == second);
  EXPECT(!fs::exists(secondCopy.string() + ".part"));

  bob.client.Disconnect();
  alice.client.Disconnect();
  fs::remove_all(tmp);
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
  MediaScenario(*url, session + "-media");
  HistoryScenario(*url, session + "-history");

  std::printf("%s\n", g_failures == 0 ? "net test passed" : "net test FAILED");
  return g_failures == 0 ? 0 : 1;
}
