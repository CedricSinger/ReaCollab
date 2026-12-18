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

#include "core/fxfiles.h"
#include "core/plugin_sync.h"
#include "core/render_sync.h"
#include "core/sha256.h"
#include "net/blob_client.h"
#include "net/media_library.h"
#include "net/plugin_files.h"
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
  std::function<void()> extra;  // more polling (plug-ins)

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
    if (extra) extra();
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

// PluginHost with the real disk and network code (what the extension does, minus REAPER).
struct TestPluginHost : PluginHost {
  net::MediaLibrary& media;
  PluginSync* sync = nullptr;
  std::map<std::string, std::string> index;
  net::InstallTargets targets;
  int rescans = 0;
  net::Worker worker;
  explicit TestPluginHost(net::MediaLibrary& m) : media(m) {}

  std::vector<PackItem> PluginFiles(const proto::PluginEntry& e) override {
    return net::PluginItems(e, net::ResolvePluginPath(e, index, ""), "");
  }
  void Pack(const std::string& job, const PackJob& j) override {
    const std::string dir = media.PackageFolder();
    worker.Run([this, job, j, dir]() -> net::Worker::Done {
      std::string error;
      auto p = net::PackPlugin(j, dir, job, error);
      return [this, job, p, error] { sync->OnPacked(job, p, error); };
    });
  }
  void UploadPackage(const std::string& hash, const std::string& path) override { media.UploadPackage(hash, path); }
  void DownloadPackage(const std::string& hash) override { media.DownloadPackage(hash); }
  void Install(const std::string& job, const std::string& path, const proto::PluginPackage& p) override {
    worker.Run([this, job, path, p]() -> net::Worker::Done {
      std::string message;
      const bool ok = net::InstallPackage(path, p, targets, message);
      return [this, job, ok, message] { sync->OnInstalled(job, ok, message); };
    });
  }
  void RemovePackage(const std::string& path) override {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
  void Rescan(const proto::PluginEntry&) override { ++rescans; }
};

// Plug-ins (M7): Bob misses Alice's VST3, asks for it, Alice sends it, Bob installs it. The
// sample Alice registered for the plug-in reaches Bob's plugin data folder.
void PluginScenario(const ServerUrl& url, const std::string& session) {
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() / ("reacollab-plugins-" + session);
  fs::remove_all(tmp);
  const std::string kA = "{00000000-0000-0000-0000-0000000000A3}";
  SessionClient::Timing timing;
  SyncEngine::Timing st;
  st.debounce = 0.05;
  st.rescanInterval = 0.2;
  SyncPeer alice(timing, st, url.http), bob(timing, st, url.http);
  net::MediaLibrary aliceMedia, bobMedia;
  aliceMedia.SetRoot((tmp / "alice" / "media").string());
  bobMedia.SetRoot((tmp / "bob" / "media").string());
  bobMedia.SetPluginDataRoot((tmp / "bob" / "plugin data").string());
  TestPluginHost aliceHost(aliceMedia), bobHost(bobMedia);
  PluginSync alicePlugins(alice.client, aliceHost, Now), bobPlugins(bob.client, bobHost, Now);
  aliceHost.sync = &alicePlugins;
  bobHost.sync = &bobPlugins;
  bobHost.targets.folders["VST3"] = (tmp / "bob" / "VST3").string();
  bobHost.targets.extrasFolder = (tmp / "bob" / "plugin data" / "Extras").string();
  for (auto [p, m, ps, h] : {std::tuple{&alice, &aliceMedia, &alicePlugins, &aliceHost},
                             std::tuple{&bob, &bobMedia, &bobPlugins, &bobHost}}) {
    p->media = m;
    p->session = session;
    p->engine.SetMedia(m);
    p->client.AddListener(ps);
    p->engine.SetStatesObserver([ps](const std::map<std::string, LocalObject>& s) { ps->SetProjectStates(s); });
    p->extra = [m, ps, h] {
      h->worker.Poll();
      m->PollPackages(*ps);
    };
  }

  // Alice's plug-in (a VST3 bundle) and a sample it loads.
  const fs::path bundle = tmp / "alice" / "VST3" / "Thing.vst3";
  const std::string binary = RandomBytes(400000, 3);
  WriteFile(bundle / "Contents" / "x86_64-win" / "Thing.vst3", binary);
  WriteFile(bundle / "Contents" / "Resources" / "moduleinfo.json", R"({"Version": "2.0.1"})");
  aliceHost.index = net::IndexPluginFolders({(tmp / "alice" / "VST3").string()});
  proto::UserManifest am;
  am.plugins.push_back({"VST3", "Thing (Someone)", "Thing.vst3", "Thing.vst3", net::ReadPluginVersion(bundle.string()), false});
  alicePlugins.SetLocalManifest(am);
  bobPlugins.SetLocalManifest({});
  const fs::path sample = tmp / "alice" / "Samples" / "kick.wav";
  const std::string kick = RandomBytes(200000, 4);
  WriteFile(sample, kick);
  bool pending = false;
  std::optional<media::Ref> sref;
  EXPECT(WaitSync({&alice}, [&] { return (sref = aliceMedia.RefForPath(sample.string(), pending)).has_value(); }));
  if (!sref) return;
  const std::string fxState = "<TRACK\nNAME A\n<FXCHAIN\n<VST \"VST3: Thing (Someone)\" Thing.vst3 0 \"\" 1{ABC} \"\"\nAAAA\n>\nFXID {F1}\n>\n>\n";
  const std::string state = fxfiles::Attach(fxState, fxfiles::Format({{"{F1}", sref->hash, "kick.wav", sample.string()}}));
  alice.project.tracks = {{kA, 0, state}};

  alice.client.Connect({url.ws, session, "Alice", "pw", "", /*create=*/true});
  EXPECT(WaitSync({&alice}, [&] { return alice.Settled() && alice.engine.Seq() >= 5; }));
  bob.client.Connect({url.ws, session, "Bob", "pw"});
  // Bob gets the track and the sample (plugin data folder), and sees the plug-in as missing.
  const fs::path bobSample = tmp / "bob" / "plugin data" / sref->hash / "kick.wav";
  EXPECT(WaitSync({&alice, &bob}, [&] {
    return bob.Settled() && bob.project.State(kA) == state && fs::exists(bobSample) && !bobPlugins.Missing().empty();
  }, 20));
  EXPECT(ReadFile(bobSample) == kick);
  EXPECT(bobMedia.PluginDataPath(*sref) == bobSample.string());
  const auto missing = bobPlugins.Missing();
  EXPECT(missing.size() == 1 && missing[0].owners.size() == 1);
  if (missing.size() != 1 || missing[0].owners.size() != 1) return;
  EXPECT(missing[0].owners[0].userId == alice.client.UserId());
  EXPECT(missing[0].owners[0].entry.version == "2.0.1");

  // Bob asks, Alice sends, Bob installs.
  const std::string id = bobPlugins.Request(missing[0].fx, alice.client.UserId());
  EXPECT(!id.empty());
  EXPECT(WaitSync({&alice, &bob}, [&] {
    const Transfer* t = alicePlugins.FindTransfer(id);
    return t && t->state == TransferState::Asked;
  }));
  alicePlugins.Send(id, {});
  EXPECT(WaitSync({&alice, &bob}, [&] {
    const Transfer* t = bobPlugins.FindTransfer(id);
    return t && t->state == TransferState::Offered;
  }, 20));
  bobPlugins.Accept(id);
  EXPECT(WaitSync({&alice, &bob}, [&] {
    const Transfer* a = alicePlugins.FindTransfer(id);
    const Transfer* b = bobPlugins.FindTransfer(id);
    return a && b && b->state == TransferState::Installed && a->state == TransferState::Received;
  }, 20));
  if (const Transfer* b = bobPlugins.FindTransfer(id); b && b->state == TransferState::Failed)
    std::fprintf(stderr, "plugin transfer failed: %s\n", b->message.c_str());
  EXPECT(ReadFile(tmp / "bob" / "VST3" / "Thing.vst3" / "Contents" / "x86_64-win" / "Thing.vst3") == binary);
  EXPECT(bobHost.rescans == 1);
  // The package is gone on the server once Bob has it.
  {
    const Transfer* b = bobPlugins.FindTransfer(id);
    ix::HttpClient http(false);
    auto args = http.createRequest(url.http + "/packages/" + (b ? b->package.hash : ""), ix::HttpClient::kHead);
    args->extraHeaders["Authorization"] = "Bearer " + bob.client.Token();
    auto r = http.head(url.http + "/packages/" + (b ? b->package.hash : ""), args);
    EXPECT(r && r->statusCode == 404);
  }

  bob.client.Disconnect();
  alice.client.Disconnect();
  fs::remove_all(tmp);
  std::printf("plugin scenario done\n");
}

// Remote rendering (§12.5): Bob lacks Alice's instrument. Alice renders the track, Bob gets
// the audio; Bob edits the track, Alice renders the change, the plug-in state stays.
struct TestRenderHost : RenderHost {
  FakeProject& project;
  net::MediaLibrary& media;
  std::filesystem::path dir;
  RenderSync* sync = nullptr;
  int rendered = 0;
  std::vector<render::TrackPlan> shown;
  TestRenderHost(FakeProject& p, net::MediaLibrary& m, std::filesystem::path d) : project(p), media(m), dir(std::move(d)) {}

  void RenderTrack(const std::string& job, const std::string& guid) override {
    ++rendered;
    const auto path = dir / (job + ".wav");
    WriteFile(path, "RIFF rendered " + project.State(guid));  // "audio" that depends on the track
    sync->OnRendered(job, path.string(), 4.0, 48000, "");
  }
  std::optional<media::Ref> FileRef(const std::string& path, bool& pending) override {
    return media.RefForPath(path, pending);
  }
  void SetRender(const std::string& guid, const std::optional<std::string>& state) override {
    if (state) project.renders[guid] = *state;
    else project.renders.erase(guid);
  }
  void ShowRenders(const std::vector<render::TrackPlan>& t) override { shown = t; }
};

void RenderScenario(const ServerUrl& url, const std::string& session) {
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() / ("reacollab-render-" + session);
  fs::remove_all(tmp);
  const std::string kA = "{00000000-0000-0000-0000-0000000000A4}";
  SessionClient::Timing timing;
  timing.releaseGrace = 0.3;
  SyncEngine::Timing st;
  st.debounce = 0.05;
  st.rescanInterval = 0.2;
  RenderSync::Timing rt;
  rt.interval = 0.1;
  rt.quiet = 0.3;
  rt.retry = 1;
  SyncPeer alice(timing, st, url.http), bob(timing, st, url.http);
  net::MediaLibrary aliceMedia, bobMedia;
  aliceMedia.SetRoot((tmp / "alice" / "media").string());
  bobMedia.SetRoot((tmp / "bob" / "media").string());
  TestPluginHost aliceHost(aliceMedia), bobHost(bobMedia);
  PluginSync alicePlugins(alice.client, aliceHost, Now), bobPlugins(bob.client, bobHost, Now);
  aliceHost.sync = &alicePlugins;
  bobHost.sync = &bobPlugins;
  proto::UserManifest am;
  am.plugins.push_back({"VST3", "Thing (Someone)", "Thing.vst3", "Thing.vst3", "1.0", true});
  alicePlugins.SetLocalManifest(am);
  bobPlugins.SetLocalManifest({});
  EngineRenderContext aliceCtx(alice.client, alice.engine, alicePlugins), bobCtx(bob.client, bob.engine, bobPlugins);
  TestRenderHost aliceRender(alice.project, aliceMedia, tmp / "alice" / "renders");
  TestRenderHost bobRender(bob.project, bobMedia, tmp / "bob" / "renders");
  RenderSync aliceSync(aliceCtx, aliceRender, Now, rt), bobSync(bobCtx, bobRender, Now, rt);
  aliceRender.sync = &aliceSync;
  bobRender.sync = &bobSync;
  for (auto [p, m, ps, rs] : {std::tuple{&alice, &aliceMedia, &alicePlugins, &aliceSync},
                              std::tuple{&bob, &bobMedia, &bobPlugins, &bobSync}}) {
    p->media = m;
    p->session = session;
    p->engine.SetMedia(m);
    p->client.AddListener(ps);
    p->engine.SetStatesObserver([ps](const std::map<std::string, LocalObject>& s) { ps->SetProjectStates(s); });
    p->extra = [p, rs] {
      rs->SetUserId(p->client.UserId());
      rs->Tick();
    };
  }

  const std::string fxChain =
      "<FXCHAIN\n<VST \"VST3i: Thing (Someone)\" Thing.vst3 0 \"\" 1{ABC} \"\"\nAAAA\n>\nFXID {F1}\n>\n";
  const std::string v1 = "<TRACK\nNAME Synth\nMUTESOLO 0 0 0\n" + fxChain + ">\n";
  alice.project.tracks = {{kA, 0, v1}};
  alice.client.Connect({url.ws, session, "Alice", "pw", "", /*create=*/true});
  EXPECT(WaitSync({&alice}, [&] { return alice.Settled() && alice.engine.Seq() >= 5; }));
  bob.client.Connect({url.ws, session, "Bob", "pw"});

  // Bob hears what Alice rendered.
  auto current = [&](const std::string& state) -> std::optional<render::Render> {
    const render::TrackPlan* t = bobSync.LastPlan().Find(kA);
    if (!t || t->status != render::Status::Current || !t->render || !bobMedia.HasLocal(t->render->audio.hash))
      return std::nullopt;
    if (bobRender.shown.size() != 1 || bobRender.shown[0].guid != kA) return std::nullopt;
    if (ReadFile(bobMedia.LocalPath(t->render->audio)) != "RIFF rendered " + state) return std::nullopt;
    return t->render;
  };
  EXPECT(WaitSync({&alice, &bob}, [&] { return bob.Settled() && current(v1).has_value(); }, 20));
  const auto first = current(v1);
  EXPECT(first && first->renderer == alice.client.UserId());
  EXPECT(aliceRender.rendered == 1);
  EXPECT(aliceRender.shown.empty());  // Alice plays the track herself
  EXPECT(alice.engine.History().Rows().size() == bob.engine.History().Rows().size());

  // Bob edits the MIDI; Alice renders the change and the plug-in state stays.
  const std::string v2 = "<TRACK\nNAME Synth\nMUTESOLO 0 0 0\n<ITEM\nPOSITION 1\n<SOURCE MIDI\nE 0 90 3c 60\n>\n>\n" +
                         fxChain + ">\n";
  bob.project.Edit(kA, v2);
  EXPECT(WaitSync({&alice, &bob}, [&] {
    return alice.project.State(kA) == v2 && current(v2).has_value() && bob.Settled();
  }, 20));
  const auto second = current(v2);
  EXPECT(second && first && second->audio.hash != first->audio.hash && second->input != first->input);
  EXPECT(alice.project.State(kA).find(fxChain) != std::string::npos);
  EXPECT(bob.project.State(kA) == v2);
  EXPECT(aliceRender.rendered == 2);

  // A mute is no new render: the render is pre-fader.
  const std::string v3 = "<TRACK\nNAME Synth\nMUTESOLO 1 0 0\n<ITEM\nPOSITION 1\n<SOURCE MIDI\nE 0 90 3c 60\n>\n>\n" +
                         fxChain + ">\n";
  bob.project.Edit(kA, v3);
  EXPECT(WaitSync({&alice, &bob}, [&] { return alice.project.State(kA) == v3 && bob.Settled(); }, 20));
  WaitSync({&alice, &bob}, [] { return false; }, 1);
  EXPECT(aliceRender.rendered == 2);
  const render::TrackPlan* t = bobSync.LastPlan().Find(kA);
  EXPECT(t && t->status == render::Status::Current && t->sharedMute);

  bob.client.Disconnect();
  alice.client.Disconnect();
  fs::remove_all(tmp);
  std::printf("render scenario done\n");
}

}  // namespace

// A client whose thread is busy (REAPER with a modal dialog, or rendering) longer than the
// server's heartbeat timeout (15 s) keeps its session and locks: the transport's keepalive
// thread pings for it.
void BusyClientScenario(const ServerUrl& url, const std::string& session) {
  const std::string track = "{00000000-0000-0000-0000-0000000000B5}";
  const ObjectRef ref = ObjectRef::Track(track);
  SessionClient::Timing timing;
  Peer carol(timing), dave(timing);
  carol.client.Connect({url.ws, session, "Carol", "pw", "", /*create=*/true});
  EXPECT(WaitFor({&carol}, [&] { return carol.client.State() == ConnState::Connected; }));
  dave.client.Connect({url.ws, session, "Dave", "pw"});
  EXPECT(WaitFor({&carol, &dave}, [&] { return dave.client.State() == ConnState::Connected; }));
  carol.client.SetSelectedTracks({track});
  EXPECT(WaitFor({&carol, &dave}, [&] { return dave.client.LockHolder(ref) == carol.client.UserId(); }));
  const std::string carolId = carol.client.UserId();

  // Carol is not pumped for 25 s (heartbeat timeout plus the server's sweep interval); Dave is.
  bool droppedMeanwhile = false;
  const double end = Now() + 25;
  while (Now() < end) {
    dave.Pump();
    const auto* c = dave.client.FindUser(carolId);
    if (!c || !c->online || dave.client.LockHolder(ref) != carolId) droppedMeanwhile = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  EXPECT(!droppedMeanwhile);
  // Carol's own server timeout must not fire on the first tick after the pause either.
  carol.Pump();
  EXPECT(carol.client.State() == ConnState::Connected);
  EXPECT(WaitFor({&carol, &dave}, [&] { return carol.client.HoldsLock(ref); }, 2));
  carol.client.Disconnect();
  dave.client.Disconnect();
}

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
  PluginScenario(*url, session + "-plugins");
  RenderScenario(*url, session + "-render");
  BusyClientScenario(*url, session + "-busy");

  std::printf("%s\n", g_failures == 0 ? "net test passed" : "net test FAILED");
  return g_failures == 0 ? 0 : 1;
}
