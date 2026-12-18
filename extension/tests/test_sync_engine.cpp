#include <cmath>
#include <cstdio>

#include "core/fxfiles.h"
#include "core/sha256.h"
#include "core/sync_engine.h"
#include "fake_project.h"
#include "core/render.h"
#include "test.h"

using reacollab::Sha256Hex;
using reacollab::SyncEngine;
using reacollab::proto::json;

namespace {

const std::string kA = "{00000000-0000-0000-0000-00000000000A}";
const std::string kB = "{00000000-0000-0000-0000-00000000000B}";
const std::string kC = "{00000000-0000-0000-0000-00000000000C}";

struct Transport : reacollab::Transport {
  std::vector<json> sent;
  void Open(const std::string&) override {}
  void Close() override {}
  void Send(const std::string& text) override { sent.push_back(json::parse(text)); }
  std::vector<json> Take(const std::string& type) {
    std::vector<json> out, rest;
    for (auto& m : sent) (m["type"] == type ? out : rest).push_back(m);
    sent = rest;
    return out;
  }
};

struct Blobs : reacollab::BlobTransfer {
  std::vector<std::string> fetches;
  std::vector<std::string> stores;
  void Fetch(const std::string& hash) override { fetches.push_back(hash); }
  void Store(const std::string& hash, const std::string&) override { stores.push_back(hash); }
};

json Ref(const std::string& type, const std::string& id) { return {{"type", type}, {"id", id}}; }
json TrackRef(const std::string& guid) { return Ref("track", guid); }

struct Fixture {
  Transport t;
  Blobs blobs;
  FakeProject project;
  double now = 100;
  reacollab::SessionClient client{t, [this] { return now; }};
  SyncEngine engine{client, project, blobs, [this] { return now; }};

  Fixture() {
    client.SetListener(&engine);
    project.tracks = {{kA, 0, "TRACK A v1\n"}, {kB, 0, "TRACK B v1\n"}};
  }

  void Server(const json& msg) { client.OnMessage(msg.dump()); }

  // Server time for `now` (RFC 3339).
  std::string Ts() const {
    char buf[64];
    std::snprintf(buf, sizeof buf, "2026-12-16T10:%02d:%06.3fZ", int(now / 60) % 60, std::fmod(now, 60.0));
    return buf;
  }

  bool Told(const std::string& part) const {
    for (const auto& n : client.Notices())
      if (n.text.find(part) != std::string::npos) return true;
    return false;
  }

  void Tick(double dt = 0.2) {
    now += dt;
    client.Tick();
    engine.Tick();
  }

  // Connects and answers the hello. Returns the sync.since request.
  json Connect(const std::string& userId, bool host, json locks = json::array()) {
    client.Connect({"ws://h:8740/ws", "demo", userId, "pw", "", host, "", "0.3", "7.39"});
    client.OnOpen();
    auto hello = t.Take("hello").at(0);
    Server({{"type", "welcome"}, {"id", hello["id"]}, {"v", 1}, {"user_id", userId}, {"token", "tok"},
            {"seq", 0},
            {"users", json::array({{{"id", userId}, {"name", userId}, {"online", true}},
                                   {{"id", "other"}, {"name", "Other"}, {"online", true}}})},
            {"locks", locks}});
    auto sync = t.Take("sync.since");
    CHECK(sync.size() == 1);
    return sync.empty() ? json{} : sync.at(0);
  }

  void Snapshot(const json& req, int64_t seq, json objects) {
    Server({{"type", "sync.snapshot"}, {"id", req["id"]}, {"v", 1}, {"seq", seq}, {"objects", objects}});
  }

  // Grants every pending lock request.
  int GrantLocks() {
    int n = 0;
    for (auto& r : t.Take("lock.request")) {
      Server({{"type", "lock.result"}, {"id", r["id"]}, {"v", 1}, {"granted", r["objects"]},
              {"denied", json::array()}});
      ++n;
    }
    return n;
  }

  // Acks the pending op.submit and returns it.
  json AckSubmit(int64_t firstSeq) {
    auto subs = t.Take("op.submit");
    CHECK(subs.size() == 1);
    if (subs.empty()) return {};
    json seqs = json::array();
    for (size_t i = 0; i < subs[0]["ops"].size(); ++i) seqs.push_back(firstSeq + int64_t(i));
    Server({{"type", "op.ack"}, {"id", subs[0]["id"]}, {"v", 1}, {"tx_id", subs[0]["tx_id"]}, {"seqs", seqs},
            {"ts", Ts()}});
    return subs[0];
  }

  // A connected host whose project is published (seq 1..N).
  void PublishedHost() {
    auto req = Connect("me", true);
    Snapshot(req, 0, json::array());
    Tick();
    Tick();
    CHECK(GrantLocks() == 2);  // tracks, then the globals with a TTL
    Tick();
    AckSubmit(1);
    Tick();
  }

  json OpFor(const json& submit, const std::string& type, const std::string& id) {
    for (const auto& op : submit["ops"])
      if (op["object_type"] == type && op["object_id"] == id) return op;
    return {};
  }

  void Broadcast(int64_t seq, const std::string& type, const std::string& id, const std::string& kind,
                 const std::optional<std::string>& before, const std::optional<std::string>& state) {
    json op{{"op_id", "op" + std::to_string(seq)}, {"seq", seq},       {"kind", kind},
            {"object_type", type},                {"object_id", id}, {"before_hash", nullptr},
            {"after_hash", nullptr}};
    if (before) op["before_hash"] = Sha256Hex(*before);
    if (state) {
      op["after_hash"] = Sha256Hex(*state);
      op["after_state"] = *state;
    }
    Server({{"type", "op.broadcast"}, {"v", 1}, {"tx_id", "tx" + std::to_string(seq)}, {"author", "other"},
            {"ts", Ts()}, {"ops", json::array({op})}});
  }
};

}  // namespace

TEST_CASE("sync: the host publishes its project into an empty session") {
  Fixture f;
  auto req = f.Connect("me", true);
  CHECK(req["last_seq"] == -1);
  f.Snapshot(req, 0, json::array());
  f.Tick();
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::Ready);
  f.Tick();  // debounce over: everything is new, locks first
  auto locks = f.t.Take("lock.request");
  CHECK(locks.size() == 2);
  CHECK(f.t.Take("op.submit").empty());
  bool sawTtl = false;
  for (auto& l : locks) {
    if (l.value("ttl_ms", 0) == 2000) {
      sawTtl = true;
      CHECK(l["objects"].size() == 4);  // tracklist, master, tempo, markers
    } else {
      CHECK(l["objects"].size() == 2);  // the two tracks
    }
    f.Server({{"type", "lock.result"}, {"id", l["id"]}, {"v", 1}, {"granted", l["objects"]},
              {"denied", json::array()}});
  }
  CHECK(sawTtl);
  f.Tick();
  auto sub = f.AckSubmit(1);
  CHECK(sub["ops"].size() == 6);
  auto opA = f.OpFor(sub, "track", kA);
  CHECK(opA["kind"] == "create");
  CHECK(opA["before_hash"].is_null());
  CHECK(opA["after_state"] == "TRACK A v1\n");
  CHECK(opA["after_hash"] == Sha256Hex("TRACK A v1\n"));
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("op.submit").empty());  // nothing more to send
  CHECK(f.engine.Seq() == 6);
  CHECK(f.engine.StatusText() == "In sync");
}

TEST_CASE("sync: a local edit of a held track is sent as an edit") {
  Fixture f;
  f.PublishedHost();
  f.project.Edit(kA, "TRACK A v2\n");
  f.Tick(0.05);
  CHECK(f.t.Take("op.submit").empty());  // still debouncing
  f.Tick();  // still holds the lock from publishing: sent right away
  auto sub = f.AckSubmit(7);
  CHECK(sub["ops"].size() == 1);
  CHECK(sub["ops"][0]["kind"] == "edit");
  CHECK(sub["ops"][0]["before_hash"] == Sha256Hex("TRACK A v1\n"));
  CHECK(sub["ops"][0]["after_state"] == "TRACK A v2\n");
  f.Tick();
  CHECK(f.t.Take("op.submit").empty());
}

TEST_CASE("sync: joining replaces the local project with the session's") {
  Fixture f;
  f.project.tracks = {{kA, 0, "TRACK A old\n"}, {kC, 0, "TRACK C local only\n"}};
  const std::string tl = reacollab::state::FormatTrackList({{kA, 0}, {kB, 0}});
  const std::string master = "MASTER vol=1\n";  // same as local: no download needed
  auto req = f.Connect("me", false);
  json objects = json::array({
      {{"object", Ref("tracklist", "tracklist")}, {"hash", Sha256Hex(tl)}, {"seq", 3}},
      {{"object", Ref("master", "master")}, {"hash", Sha256Hex(master)}, {"seq", 1}},
      {{"object", TrackRef(kA)}, {"hash", Sha256Hex("TRACK A server\n")}, {"seq", 4}},
      {{"object", TrackRef(kB)}, {"hash", Sha256Hex("TRACK B server\n")}, {"seq", 5}},
  });
  f.Snapshot(req, 5, objects);
  f.Tick();
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::Syncing);
  CHECK(f.blobs.fetches.size() == 3);  // tracklist, A, B (master is equal)
  f.engine.OnBlobFetched(Sha256Hex(tl), tl);
  f.engine.OnBlobFetched(Sha256Hex("TRACK A server\n"), std::string("TRACK A server\n"));
  f.engine.OnBlobFetched(Sha256Hex("TRACK B server\n"), std::string("corrupt"));  // hash mismatch
  f.Tick();
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::Syncing);
  f.Tick(3);  // retry after the delay
  CHECK(f.blobs.fetches.size() == 4);
  f.engine.OnBlobFetched(Sha256Hex("TRACK B server\n"), std::string("TRACK B server\n"));
  f.Tick();
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::Ready);
  CHECK(f.project.tracks.size() == 2);
  CHECK(f.project.tracks[0].guid == kA);
  CHECK(f.project.State(kA) == "TRACK A server\n");
  CHECK(f.project.State(kB) == "TRACK B server\n");
  CHECK(f.project.Find(kC) == f.project.tracks.end());
  f.Tick();
  f.Tick();
  // tempo and markers do not exist on the server yet: they are created (implicit locks).
  auto locks = f.t.Take("lock.request");
  CHECK(locks.size() == 1);
  CHECK(locks.size() == 1 && locks[0]["objects"].size() == 2);
  CHECK(f.engine.Seq() == 5);
}

TEST_CASE("sync: a non-host waits for the host, then takes its project") {
  Fixture f;
  auto req = f.Connect("me", false);
  f.Snapshot(req, 0, json::array());
  f.Tick();
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::WaitingForHost);
  f.project.Edit(kA, "TRACK A local edit\n");
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("lock.request").empty());  // nothing is sent while waiting

  const std::string tl = reacollab::state::FormatTrackList({{kC, 0}});
  json ops = json::array();
  int64_t seq = 1;
  for (auto [type, id, st] : std::vector<std::tuple<std::string, std::string, std::string>>{
           {"tracklist", "tracklist", tl}, {"track", kC, "TRACK C host\n"}}) {
    ops.push_back({{"op_id", "o" + std::to_string(seq)}, {"seq", seq++}, {"kind", "create"},
                   {"object_type", type}, {"object_id", id}, {"before_hash", nullptr},
                   {"after_hash", Sha256Hex(st)}, {"after_state", st}});
  }
  f.Server({{"type", "op.broadcast"}, {"v", 1}, {"tx_id", "pub"}, {"author", "host"}, {"ops", ops}});
  f.Tick();
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::Ready);
  CHECK(f.project.tracks.size() == 1);
  CHECK(f.project.State(kC) == "TRACK C host\n");
}

TEST_CASE("sync: remote changes are applied and not sent back") {
  Fixture f;
  f.PublishedHost();
  const int appliesBefore = f.project.applies;
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B remote\n");
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B remote\n");
  CHECK(f.project.applies == appliesBefore + 1);
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("lock.request").empty());
  CHECK(f.t.Take("op.submit").empty());
  CHECK(f.engine.Seq() == 7);
  // The same op again (e.g. also in a sync answer) is ignored.
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B stale\n");
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B remote\n");
}

TEST_CASE("sync: editing a track someone else holds is undone") {
  Fixture f;
  f.PublishedHost();
  f.Server({{"type", "lock.changed"}, {"v", 1}, {"changes", json::array({{{"object", TrackRef(kB)}, {"holder", "other"}}})}});
  f.project.Edit(kB, "TRACK B my unauthorized edit\n");
  f.Tick();
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B v1\n");
  CHECK(f.t.Take("op.submit").empty());
  CHECK(f.t.Take("lock.request").empty());
  bool told = false;
  for (const auto& n : f.client.Notices())
    if (n.text.find("Undid your change") != std::string::npos && n.text.find("Other") != std::string::npos)
      told = true;
  CHECK(told);
}

TEST_CASE("sync: moving an item onto a held track undoes both sides") {
  Fixture f;
  f.project.tracks = {{kA, 0, "TRACK A\nIGUID {item1}\n"}, {kB, 0, "TRACK B\n"}};
  f.PublishedHost();
  f.Server({{"type", "lock.changed"}, {"v", 1}, {"changes", json::array({{{"object", TrackRef(kB)}, {"holder", "other"}}})}});
  f.project.tracks[0].state = "TRACK A\n";
  f.project.tracks[1].state = "TRACK B\nIGUID {item1}\n";
  f.project.count++;
  f.Tick();
  f.Tick();
  CHECK(f.project.State(kA) == "TRACK A\nIGUID {item1}\n");
  CHECK(f.project.State(kB) == "TRACK B\n");
  CHECK(f.t.Take("op.submit").empty());
}

TEST_CASE("sync: a new track is created together with the tracklist") {
  Fixture f;
  f.PublishedHost();
  f.project.AddTrack(kC, "TRACK C new\n");
  f.Tick();
  f.Tick();
  f.GrantLocks();
  f.Tick();
  auto sub = f.AckSubmit(7);
  CHECK(sub["ops"].size() == 2);
  CHECK(f.OpFor(sub, "track", kC)["kind"] == "create");
  CHECK(f.OpFor(sub, "tracklist", "tracklist")["kind"] == "edit");
}

TEST_CASE("sync: a rejected transaction is undone locally") {
  Fixture f;
  f.PublishedHost();
  f.project.RemoveTrack(kB);
  f.Tick();
  f.Tick();
  f.GrantLocks();
  f.Tick();
  auto subs = f.t.Take("op.submit");
  CHECK(subs.size() == 1);
  CHECK(f.OpFor(subs[0], "track", kB)["kind"] == "delete");
  f.Server({{"type", "op.reject"}, {"id", subs[0]["id"]}, {"v", 1}, {"tx_id", subs[0]["tx_id"]},
            {"reason", "lock"}, {"conflicts", json::array({{{"object", TrackRef(kB)}, {"holder", "other"}}})}});
  f.Tick();
  CHECK(f.project.tracks.size() == 2);
  CHECK(f.project.State(kB) == "TRACK B v1\n");
}

TEST_CASE("sync: reconnect catches up with sync.ops and treats our committed tx as acked") {
  Fixture f;
  f.PublishedHost();
  f.project.Edit(kA, "TRACK A offline-ish\n");
  f.Tick();
  f.Tick();
  f.GrantLocks();
  f.Tick();
  auto sub = f.t.Take("op.submit").at(0);
  // The connection drops before the ack arrives; the server did commit it.
  f.client.OnClosed("network");
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::Offline);
  f.Tick(2);
  f.client.OnOpen();
  auto hello = f.t.Take("hello").at(0);
  f.Server({{"type", "welcome"}, {"id", hello["id"]}, {"v", 1}, {"user_id", "me"}, {"token", "tok"}, {"seq", 8},
            {"users", json::array()}, {"locks", json::array()}});
  auto req = f.t.Take("sync.since").at(0);
  CHECK(req["last_seq"] == 6);
  json mine = sub["ops"][0];
  mine["seq"] = 7;
  mine.erase("after_state");
  json theirs{{"op_id", "x"}, {"seq", 8}, {"kind", "edit"}, {"object_type", "track"}, {"object_id", kB},
              {"before_hash", Sha256Hex("TRACK B v1\n")}, {"after_hash", Sha256Hex("TRACK B v9\n")}};
  f.Server({{"type", "sync.ops"}, {"id", req["id"]}, {"v", 1}, {"seq", 8},
            {"transactions", json::array({{{"tx_id", sub["tx_id"]}, {"author", "me"}, {"ops", json::array({mine})}},
                                          {{"tx_id", "t8"}, {"author", "other"}, {"ops", json::array({theirs})}}})}});
  f.Tick();
  CHECK(f.blobs.fetches.size() == 1);
  f.engine.OnBlobFetched(Sha256Hex("TRACK B v9\n"), std::string("TRACK B v9\n"));
  f.Tick();
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::Ready);
  CHECK(f.project.State(kB) == "TRACK B v9\n");
  CHECK(f.project.State(kA) == "TRACK A offline-ish\n");
  CHECK(f.engine.Seq() == 8);
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("op.submit").empty());
}

TEST_CASE("sync: states that are not valid UTF-8 are uploaded, not sent inline") {
  Fixture f;
  f.PublishedHost();
  const std::string latin1 = "TRACK A\nFILE \"C:\\Gr\xfc\xdf" "e.wav\"\n";
  f.project.Edit(kA, latin1);
  f.Tick();
  f.Tick();
  CHECK(f.blobs.stores.size() == 1);
  CHECK(f.t.Take("op.submit").empty());  // waits for the upload
  f.engine.OnBlobStored(Sha256Hex(latin1), true);
  auto sub = f.AckSubmit(7);
  CHECK(sub["ops"].size() == 1);
  CHECK(!sub["ops"][0].contains("after_state"));
  CHECK(sub["ops"][0]["after_hash"] == Sha256Hex(latin1));
}

// ---------------------------------------------------------------------------
// Playback deferral (M4)
// ---------------------------------------------------------------------------

namespace {

void LockChanged(Fixture& f, const json& object, const std::string& holder) {
  f.Server({{"type", "lock.changed"}, {"v", 1}, {"changes", json::array({{{"object", object}, {"holder", holder}}})}});
}
void LockChanged(Fixture& f, const std::string& guid, const std::string& holder) {
  LockChanged(f, TrackRef(guid), holder);
}

// A broadcast whose state has to be downloaded (no inline after_state).
void BroadcastByHash(Fixture& f, int64_t seq, const std::string& guid, const std::string& before,
                     const std::string& state) {
  json op{{"op_id", "op" + std::to_string(seq)}, {"seq", seq}, {"kind", "edit"}, {"object_type", "track"},
          {"object_id", guid}, {"before_hash", Sha256Hex(before)}, {"after_hash", Sha256Hex(state)}};
  f.Server({{"type", "op.broadcast"}, {"v", 1}, {"tx_id", "tx" + std::to_string(seq)}, {"author", "other"},
            {"ops", json::array({op})}});
}

bool Told(Fixture& f, const std::string& part) {
  for (const auto& n : f.client.Notices())
    if (n.text.find(part) != std::string::npos) return true;
  return false;
}

}  // namespace

TEST_CASE("defer: remote changes during playback are applied after stop, merged and in order") {
  Fixture f;
  f.PublishedHost();
  LockChanged(f, kB, "other");
  LockChanged(f, Ref("markers", "markers"), "other");  // our publishing TTL lock expired
  f.engine.SetTransport(true, false);
  const int applies = f.project.applies;
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B v2\n");
  f.Tick();
  f.Broadcast(8, "track", kB, "edit", "TRACK B v2\n", "TRACK B v3\n");
  f.Broadcast(9, "markers", "markers", "edit", "MARKERS 1\n", "MARKERS 1\nM 1 2 0 0 intro\n");
  f.Tick();
  f.Tick();
  CHECK(f.engine.Deferring());
  CHECK(f.project.applies == applies);
  CHECK(f.project.State(kB) == "TRACK B v1\n");
  CHECK(f.engine.PendingIncoming() == 1);  // merged
  CHECK(f.engine.PendingChanges() == 2);   // track B, markers
  CHECK(f.engine.StatusText() == "2 changes wait for playback to stop");
  CHECK(f.engine.Seq() == 6);

  f.engine.SetTransport(false, false);  // stop
  f.Tick();
  CHECK(!f.engine.Deferring());
  CHECK(f.project.applies == applies + 1);  // one block
  CHECK(f.project.State(kB) == "TRACK B v3\n");
  CHECK(f.project.globals["markers"] == "MARKERS 1\nM 1 2 0 0 intro\n");
  CHECK(f.engine.Seq() == 9);
  CHECK(f.engine.PendingChanges() == 0);
  CHECK(f.engine.StatusText() == "In sync");
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("lock.request").empty());
  CHECK(f.t.Take("op.submit").empty());
}

TEST_CASE("defer: states are downloaded during playback, replaced ones not at all") {
  Fixture f;
  f.PublishedHost();
  LockChanged(f, kB, "other");
  f.engine.SetTransport(false, true);  // recording
  BroadcastByHash(f, 7, kB, "TRACK B v1\n", "TRACK B v2\n");
  BroadcastByHash(f, 8, kB, "TRACK B v2\n", "TRACK B v3\n");
  f.Tick();
  CHECK(f.blobs.fetches.size() == 1);  // v2 was replaced before it was fetched
  CHECK(f.blobs.fetches.size() == 1 && f.blobs.fetches[0] == Sha256Hex("TRACK B v3\n"));
  f.engine.OnBlobFetched(Sha256Hex("TRACK B v3\n"), std::string("TRACK B v3\n"));
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B v1\n");
  f.engine.SetTransport(false, false);
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B v3\n");
  CHECK(f.engine.Seq() == 8);
}

TEST_CASE("defer: local edits are still sent during playback") {
  Fixture f;
  f.PublishedHost();
  LockChanged(f, kB, "other");
  f.engine.SetTransport(true, false);
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B remote\n");
  f.project.Edit(kA, "TRACK A mine\n");
  f.Tick();
  f.Tick();
  auto sub = f.AckSubmit(8);
  CHECK(sub["ops"].size() == 1);
  CHECK(f.OpFor(sub, "track", kA)["before_hash"] == Sha256Hex("TRACK A v1\n"));
  CHECK(f.project.State(kB) == "TRACK B v1\n");  // still held back
  CHECK(f.engine.Seq() == 6);                     // 7 is not applied yet
  f.engine.SetTransport(false, false);
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B remote\n");
  CHECK(f.project.State(kA) == "TRACK A mine\n");
  CHECK(f.engine.Seq() == 8);
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("op.submit").empty());
}

TEST_CASE("defer: modes") {
  {
    Fixture f;
    f.PublishedHost();
    LockChanged(f, kB, "other");
    f.engine.SetDeferMode(SyncEngine::DeferMode::RecordingOnly);
    f.engine.SetTransport(true, false);  // playing: applied right away
    f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B v2\n");
    f.Tick();
    CHECK(f.project.State(kB) == "TRACK B v2\n");
    f.engine.SetTransport(true, true);  // recording: held back
    f.Broadcast(8, "track", kB, "edit", "TRACK B v2\n", "TRACK B v3\n");
    f.Tick();
    CHECK(f.project.State(kB) == "TRACK B v2\n");
    f.engine.SetTransport(false, false);
    f.Tick();
    CHECK(f.project.State(kB) == "TRACK B v3\n");
  }
  {
    Fixture f;
    f.PublishedHost();
    LockChanged(f, kB, "other");
    f.engine.SetDeferMode(SyncEngine::DeferMode::Never);
    f.engine.SetTransport(true, true);
    f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B v2\n");
    f.Tick();
    CHECK(f.project.State(kB) == "TRACK B v2\n");
  }
  CHECK(reacollab::ParseDeferMode("recording_only") == SyncEngine::DeferMode::RecordingOnly);
  CHECK(!reacollab::ParseDeferMode("sometimes"));
  CHECK(std::string(reacollab::ToString(SyncEngine::DeferMode::Always)) == "always");
}

TEST_CASE("defer: a track we take over gets its held-back changes right away") {
  Fixture f;
  f.PublishedHost();
  LockChanged(f, kB, "other");
  f.engine.SetTransport(true, false);
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B theirs\n");
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B v1\n");
  LockChanged(f, kB, "");    // they release it
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B v1\n");  // nobody holds it: still waits
  LockChanged(f, kB, "me");  // we take it (e.g. selected it)
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B theirs\n");  // before we edit it
  CHECK(f.engine.Seq() == 7);
  f.project.Edit(kB, "TRACK B mine\n");
  f.Tick();
  f.Tick();
  auto sub = f.AckSubmit(8);
  CHECK(f.OpFor(sub, "track", kB)["before_hash"] == Sha256Hex("TRACK B theirs\n"));
}

TEST_CASE("defer: editing an object changed by someone else during playback takes their version") {
  Fixture f;
  f.PublishedHost();
  LockChanged(f, kB, "other");
  LockChanged(f, Ref("markers", "markers"), "other");
  f.engine.SetTransport(true, false);
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B theirs\n");
  f.Broadcast(8, "markers", "markers", "edit", "MARKERS 1\n", "MARKERS 1\nM 1 4 0 0 verse\n");
  f.Tick();
  LockChanged(f, kB, "");
  f.project.Edit(kB, "TRACK B mine, based on v1\n");
  f.Tick();
  f.Tick();
  CHECK(Told(f, "while you were playing"));
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B theirs\n");
  CHECK(f.project.globals["markers"] == "MARKERS 1\nM 1 4 0 0 verse\n");  // everything held back
  CHECK(f.engine.Seq() == 8);
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("lock.request").empty());
  CHECK(f.t.Take("op.submit").empty());
}

TEST_CASE("defer: joining is not held back") {
  Fixture f;
  f.engine.SetTransport(true, false);
  const std::string tl = reacollab::state::FormatTrackList({{kC, 0}});
  auto req = f.Connect("me", false);
  f.Snapshot(req, 2, json::array({
                         {{"object", Ref("tracklist", "tracklist")}, {"hash", Sha256Hex(tl)}, {"seq", 1}},
                         {{"object", TrackRef(kC)}, {"hash", Sha256Hex("TRACK C\n")}, {"seq", 2}},
                     }));
  f.Tick();
  f.engine.OnBlobFetched(Sha256Hex(tl), tl);
  f.engine.OnBlobFetched(Sha256Hex("TRACK C\n"), std::string("TRACK C\n"));
  f.Tick();
  CHECK(f.engine.GetPhase() == SyncEngine::Phase::Ready);
  CHECK(f.project.tracks.size() == 1);
  CHECK(f.project.State(kC) == "TRACK C\n");
}

// Regression (M3): an ack arriving right after another user's broadcast with a lower seq
// moved seq past it, so the broadcast was skipped as "already applied".
TEST_CASE("sync: a broadcast before our ack is still applied") {
  Fixture f;
  f.PublishedHost();
  LockChanged(f, kB, "other");
  f.project.Edit(kA, "TRACK A mine\n");
  f.Tick();
  f.Tick();
  auto subs = f.t.Take("op.submit");
  CHECK(subs.size() == 1);
  BroadcastByHash(f, 7, kB, "TRACK B v1\n", "TRACK B theirs\n");
  f.Server({{"type", "op.ack"}, {"id", subs.at(0)["id"]}, {"v", 1}, {"tx_id", subs.at(0)["tx_id"]},
            {"seqs", json::array({8})}});
  f.Tick();
  CHECK(f.engine.Seq() == 6);
  f.engine.OnBlobFetched(Sha256Hex("TRACK B theirs\n"), std::string("TRACK B theirs\n"));
  f.Tick();
  CHECK(f.project.State(kB) == "TRACK B theirs\n");
  CHECK(f.project.State(kA) == "TRACK A mine\n");
  CHECK(f.engine.Seq() == 8);
}

TEST_CASE("sync: a track added here while a remote track list is applied is still sent") {
  Fixture f;
  f.PublishedHost();
  const std::string tl = reacollab::state::FormatTrackList({{kB, 0}, {kA, 0}});  // reordered remotely
  f.project.AddTrack(kC, "TRACK C new\n");
  f.Broadcast(7, "tracklist", "tracklist", "edit", reacollab::state::FormatTrackList({{kA, 0}, {kB, 0}}), tl);
  f.Tick();  // remote list applied; C stays after the listed tracks
  CHECK(f.project.tracks.size() == 3);
  f.Tick();
  f.Tick();
  f.GrantLocks();
  f.Tick();
  auto sub = f.AckSubmit(8);
  CHECK(f.OpFor(sub, "track", kC)["kind"] == "create");
  CHECK(f.OpFor(sub, "tracklist", "tracklist")["kind"] == "edit");
  CHECK(f.OpFor(sub, "tracklist", "tracklist")["before_hash"] == Sha256Hex(tl));
}

// ---------------------------------------------------------------------------
// Media (M5)
// ---------------------------------------------------------------------------

namespace {

struct FakeMedia : reacollab::MediaTransfer {
  std::vector<std::string> uploads;
  std::vector<reacollab::media::Ref> downloads;
  std::vector<reacollab::media::Ref> pluginDownloads;
  std::set<std::string> local;
  void Upload(const std::string& hash) override { uploads.push_back(hash); }
  void Download(const reacollab::media::Ref& ref) override { downloads.push_back(ref); }
  void DownloadPluginFile(const reacollab::media::Ref& ref) override { pluginDownloads.push_back(ref); }
  bool HasLocal(const std::string& hash) override { return local.count(hash) > 0; }
};

const std::string kM1(64, '1');
const std::string kM2(64, '2');

std::string WithMedia(const std::string& name, const std::string& hash, const std::string& file) {
  return "TRACK " + name + "\n<ITEM\n<SOURCE WAVE\nFILE \"media/" + hash + "/" + file + "\"\n>\n>\n";
}

}  // namespace

TEST_CASE("media: new media is uploaded before the transaction that uses it") {
  Fixture f;
  FakeMedia media;
  f.engine.SetMedia(&media);
  f.PublishedHost();
  const std::string st = WithMedia("A", kM1, "a.wav");
  f.project.Edit(kA, st);
  f.Tick();
  f.Tick();
  CHECK(media.uploads == std::vector<std::string>{kM1});
  CHECK(f.t.Take("op.submit").empty());
  CHECK(f.engine.StatusText() == "Uploading media (1 file)…");
  f.engine.OnMediaUploaded(kM1, true);
  auto sub = f.AckSubmit(7);
  CHECK(sub["ops"].size() == 1 && sub["ops"][0]["media_refs"] == json::array({kM1}));
  f.Tick();
  // Known to be on the server now: no second upload.
  f.project.Edit(kA, st + "VOL 0.5\n");
  f.Tick();
  f.Tick();
  CHECK(media.uploads.size() == 1);
  f.AckSubmit(8);
}

TEST_CASE("media: a failed upload is retried, missing_media uploads again") {
  Fixture f;
  FakeMedia media;
  f.engine.SetMedia(&media);
  f.PublishedHost();
  f.project.Edit(kA, WithMedia("A", kM1, "a.wav"));
  f.Tick();
  f.Tick();
  f.engine.OnMediaUploaded(kM1, false);
  CHECK(Told(f, "media file failed"));
  f.Tick();
  CHECK(media.uploads.size() == 1);  // waits a bit
  f.Tick(12);
  f.Tick();
  f.GrantLocks();  // the implicit lock ran out meanwhile
  f.Tick();
  CHECK(media.uploads.size() == 2);
  f.engine.OnMediaUploaded(kM1, true);
  auto subs = f.t.Take("op.submit");
  CHECK(subs.size() == 1);
  if (subs.empty()) return;
  f.Server({{"type", "op.reject"}, {"id", subs.at(0)["id"]}, {"v", 1}, {"tx_id", subs.at(0)["tx_id"]},
            {"reason", "missing_media"}, {"missing", json::array({kM1})}});
  f.Tick(3);
  f.Tick();
  f.GrantLocks();
  f.Tick();
  CHECK(media.uploads.size() == 3);
}

TEST_CASE("media: states are not sent while their media is being hashed") {
  Fixture f;
  FakeMedia media;
  f.engine.SetMedia(&media);
  f.PublishedHost();
  f.project.incomplete.insert(kA);
  f.project.Edit(kA, "TRACK A with a new recording\n");
  f.Tick();
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("op.submit").empty());
  f.project.incomplete.clear();
  f.Tick(0.6);
  CHECK(f.t.Take("op.submit").size() == 1);
}

TEST_CASE("media: incoming media is downloaded; the track is applied again when it is there") {
  Fixture f;
  FakeMedia media;
  media.local.insert(kM2);  // already here: no download
  f.engine.SetMedia(&media);
  f.PublishedHost();
  LockChanged(f, kB, "other");
  const std::string st = WithMedia("B", kM1, "b.wav") + WithMedia("B2", kM2, "c.wav");
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", st);
  f.Tick();
  CHECK(f.project.State(kB) == st);  // applied without waiting (offline until downloaded)
  CHECK(media.downloads.size() == 1 && media.downloads[0] == (reacollab::media::Ref{kM1, "b.wav"}));
  CHECK(f.engine.StatusText() == "Downloading media (1 file)…");
  const int applies = f.project.applies;
  f.engine.SetTransport(true, false);  // refreshing waits for playback to stop, too
  media.local.insert(kM1);
  f.engine.OnMediaReady(kM1);
  f.Tick();
  CHECK(f.project.applies == applies);
  f.engine.SetTransport(false, false);
  f.Tick();
  CHECK(f.project.applies == applies + 1);
  CHECK(f.project.State(kB) == st);
  CHECK(f.engine.StatusText() == "In sync");
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("lock.request").empty());
  CHECK(f.t.Take("op.submit").empty());
  // Also as part of another object's state later: nothing is downloaded twice.
  f.Broadcast(8, "track", kB, "edit", st, st + "VOL 1\n");
  f.Tick();
  CHECK(media.downloads.size() == 1);
}

TEST_CASE("plugin files: registered files are uploaded with the state and downloaded by receivers") {
  Fixture f;
  FakeMedia media;
  f.engine.SetMedia(&media);
  f.PublishedHost();
  const std::string fx = "{11111111-1111-1111-1111-111111111111}";
  const std::string reg = reacollab::fxfiles::Format({{fx, kM1, "kick.wav", "/Users/a/kick.wav"}});
  const std::string st = reacollab::fxfiles::Attach("<TRACK\nNAME A\n>\n", reg);
  f.project.Edit(kA, st);
  f.Tick();
  f.Tick();
  CHECK(media.uploads == std::vector<std::string>{kM1});
  f.engine.OnMediaUploaded(kM1, true);
  auto sub = f.AckSubmit(7);
  CHECK(sub["ops"].size() == 1 && sub["ops"][0]["media_refs"] == json::array({kM1}));

  LockChanged(f, kB, "other");
  const std::string theirs =
      reacollab::fxfiles::Attach("<TRACK\nNAME B\n>\n", reacollab::fxfiles::Format({{fx, kM2, "pad.wav", "C:\\s\\pad.wav"}}));
  f.Broadcast(8, "track", kB, "edit", "TRACK B v1\n", theirs);
  f.Tick();
  CHECK(media.downloads.empty());
  CHECK(media.pluginDownloads.size() == 1 && media.pluginDownloads[0] == (reacollab::media::Ref{kM2, "pad.wav"}));
}

TEST_CASE("apply: problems the project reports become notices on the object") {
  Fixture f;
  f.PublishedHost();
  LockChanged(f, kB, "other");
  f.project.warnings.push_back({reacollab::proto::ObjectRef::Track(kB), "plugin did not take the new path"});
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B v2\n");
  f.Tick();
  CHECK(Told(f, "plugin did not take the new path"));
  bool onObject = false;
  for (const auto& n : f.client.Notices())
    if (n.text == "plugin did not take the new path") onObject = n.object == reacollab::proto::ObjectRef::Track(kB);
  CHECK(onObject);
}

// ---------------------------------------------------------------------------
// History, collab undo/redo, restore (M6)
// ---------------------------------------------------------------------------

namespace {

// Edits track A as "me" and gets it acked as seq `seq`.
void EditAndAck(Fixture& f, const std::string& state, int64_t seq, const std::string& label = {}) {
  f.project.undoLabel = label;
  f.project.Edit(kA, state);
  f.Tick();
  f.GrantLocks();
  f.Tick();
  f.AckSubmit(seq);
  f.Tick();
}

// Answers the pending blob fetches with the given states.
void Serve(Fixture& f, const std::vector<std::string>& states) {
  for (const auto& st : states)
    for (const auto& h : f.blobs.fetches)
      if (h == Sha256Hex(st)) f.engine.OnBlobFetched(h, st);
  f.blobs.fetches.clear();
}

}  // namespace

TEST_CASE("history: loaded on join, fed by acks and broadcasts, labels are sent") {
  Fixture f;
  f.PublishedHost();
  auto reqs = f.t.Take("history.request");
  CHECK(reqs.size() == 1);
  CHECK(reqs.size() == 1 && reqs[0]["before_seq"] == 0 && reqs[0]["limit"] == 200);
  f.Server({{"type", "history.result"}, {"id", reqs[0]["id"]}, {"v", 1}, {"transactions", json::array()},
            {"more", false}});
  f.Tick();
  CHECK(f.t.Take("history.request").empty());

  f.project.undoLabel = "Track volume change";
  f.project.Edit(kA, "TRACK A v2\n");
  f.Tick();
  f.GrantLocks();
  f.Tick();
  auto sub = f.AckSubmit(7);
  CHECK(sub["label"] == "Track volume change");
  f.Broadcast(8, "track", kB, "edit", "TRACK B v1\n", "TRACK B v2\n");
  f.Tick();
  const auto& rows = f.engine.History().Rows();
  CHECK(rows.size() == 3);  // publish, my edit, their edit
  CHECK(rows.size() == 3 && rows[1].label == "Track volume change" && rows[1].author == "me");
  CHECK(rows.size() == 3 && rows[2].author == "other" && rows[2].firstSeq == 8);
  CHECK(f.engine.NextUndoLabel() == std::optional<std::string>("Track volume change"));
}

TEST_CASE("undo: reverts my last change and can be redone") {
  Fixture f;
  f.PublishedHost();
  EditAndAck(f, "TRACK A v2\n", 7, "Edit A");
  const auto editOp = f.engine.History().NextUndo("me")->objects[0].lastOpId;

  f.engine.Undo();
  f.Tick();
  f.GrantLocks();
  f.Tick();
  CHECK(f.blobs.fetches.size() == 1);  // v1 is neither the server's nor the local state anymore
  Serve(f, {"TRACK A v1\n"});
  f.Tick();
  f.GrantLocks();
  f.Tick();
  CHECK(f.project.State(kA) == "TRACK A v1\n");  // applied right away
  auto sub = f.AckSubmit(8);
  CHECK(sub["label"] == "Undo: Edit A");
  CHECK(sub["ops"].size() == 1);
  auto op = sub["ops"][0];
  CHECK(op["kind"] == "undo");
  CHECK(op["reverts_op_id"] == editOp);
  CHECK(op["before_hash"] == Sha256Hex("TRACK A v2\n"));
  CHECK(op["after_state"] == "TRACK A v1\n");
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("op.submit").empty());  // the applied state is not sent again as an edit
  CHECK(f.engine.NextRedoLabel() == std::optional<std::string>("Edit A"));

  f.engine.Redo();
  for (int i = 0; i < 3; ++i) {
    f.Tick();
    f.GrantLocks();
    Serve(f, {"TRACK A v2\n"});
  }
  auto redo = f.AckSubmit(9);
  CHECK(redo["ops"][0]["kind"] == "redo");
  CHECK(redo["ops"][0]["reverts_op_id"] == sub["ops"][0]["op_id"]);
  CHECK(redo["ops"][0]["after_state"] == "TRACK A v2\n");
  CHECK(f.project.State(kA) == "TRACK A v2\n");
  f.Tick();
  CHECK(!f.engine.NextRedoLabel());
  CHECK(f.engine.NextUndoLabel() == std::optional<std::string>("Edit A"));
}

TEST_CASE("undo: right after an edit, the edit is sent first and then undone") {
  Fixture f;
  f.PublishedHost();
  f.project.undoLabel = "Quick";
  f.project.Edit(kA, "TRACK A v2\n");
  f.engine.Undo();  // before the edit was sent
  f.Tick();
  f.GrantLocks();
  f.Tick();
  auto edit = f.AckSubmit(7);
  CHECK(edit["ops"][0]["kind"] == "edit");
  for (int i = 0; i < 3; ++i) {
    f.Tick();
    f.GrantLocks();
  }
  // v1 is the state the session had before: still known locally as a server state? No, so
  // it is fetched.
  Serve(f, {"TRACK A v1\n"});
  f.Tick();
  f.GrantLocks();
  f.Tick();
  auto undo = f.AckSubmit(8);
  CHECK(undo["ops"][0]["kind"] == "undo");
  CHECK(undo["ops"][0]["reverts_op_id"] == edit["ops"][0]["op_id"]);
  CHECK(f.project.State(kA) == "TRACK A v1\n");
}

TEST_CASE("undo: refused when someone else changed the object since") {
  Fixture f;
  f.PublishedHost();
  EditAndAck(f, "TRACK A v2\n", 7, "Mine");
  f.Broadcast(8, "track", kA, "edit", "TRACK A v2\n", "TRACK A v3\n");
  f.Tick();
  f.engine.Undo();
  f.Tick();
  f.Tick();
  CHECK(f.Told("Other changed track:" + kA + " since"));
  CHECK(f.t.Take("op.submit").empty());
  CHECK(!f.engine.RevertInProgress());
  CHECK(f.project.State(kA) == "TRACK A v3\n");
}

TEST_CASE("undo: refused while someone else holds the object") {
  Fixture f;
  f.PublishedHost();
  EditAndAck(f, "TRACK A v2\n", 7, "Mine");
  for (int i = 0; i < 15; ++i) f.Tick();  // my lock is released after the grace period
  f.Server({{"type", "lock.changed"}, {"v", 1}, {"changes", json::array({{{"object", TrackRef(kA)}, {"holder", "other"}}})}});
  f.engine.Undo();
  for (int i = 0; i < 3; ++i) {
    f.Tick();
    Serve(f, {"TRACK A v1\n"});
  }
  CHECK(f.Told("Other is editing track:" + kA));
  CHECK(f.t.Take("op.submit").empty());
  CHECK(f.project.State(kA) == "TRACK A v2\n");
}

TEST_CASE("undo: nothing to undo, and the first publish cannot be undone") {
  Fixture f;
  f.PublishedHost();
  f.Tick();
  f.engine.Undo();
  f.Tick();
  CHECK(f.Told("Cannot undo sharing the project with the session."));
  CHECK(!f.engine.RevertInProgress());

  Fixture g;
  auto req = g.Connect("me", false);
  g.Snapshot(req, 0, json::array());
  g.Tick();
  g.engine.Redo();
  g.Tick();
  CHECK(g.Told("Cannot redo now") || g.Told("Nothing to redo."));
}

TEST_CASE("undo: a rejected undo puts the server's state back") {
  Fixture f;
  f.PublishedHost();
  EditAndAck(f, "TRACK A v2\n", 7, "Mine");
  f.engine.Undo();
  for (int i = 0; i < 3; ++i) {
    f.Tick();
    f.GrantLocks();
    Serve(f, {"TRACK A v1\n"});
  }
  auto subs = f.t.Take("op.submit");
  CHECK(subs.size() == 1);
  CHECK(f.project.State(kA) == "TRACK A v1\n");
  f.Server({{"type", "op.reject"}, {"id", subs.at(0)["id"]}, {"v", 1}, {"tx_id", subs.at(0)["tx_id"]},
            {"reason", "invalid"}, {"message", "nope"}});
  f.Tick();
  CHECK(f.project.State(kA) == "TRACK A v2\n");
  CHECK(f.Told("Undo of \"Mine\" did not go through: invalid (nope)"));
}

TEST_CASE("undo: an undone track creation deletes the track, redo brings it back") {
  Fixture f;
  f.PublishedHost();
  f.project.undoLabel = "Insert track";
  f.project.AddTrack(kC, "TRACK C\n");
  f.Tick();
  f.GrantLocks();
  f.Tick();
  f.GrantLocks();
  f.Tick();
  auto add = f.AckSubmit(7);
  CHECK(add["ops"].size() == 2);  // tracklist + track C
  f.Tick();

  f.engine.Undo();
  for (int i = 0; i < 3; ++i) {
    f.Tick();
    f.GrantLocks();
    Serve(f, {reacollab::state::FormatTrackList({{kA, 0}, {kB, 0}})});
  }
  auto undo = f.AckSubmit(9);
  CHECK(undo["ops"].size() == 2);
  CHECK(f.OpFor(undo, "track", kC)["after_hash"].is_null());
  CHECK(f.project.Find(kC) == f.project.tracks.end());
  f.Tick();
  f.Tick();
  CHECK(f.t.Take("op.submit").empty());

  f.engine.Redo();
  for (int i = 0; i < 3; ++i) {
    f.Tick();
    f.GrantLocks();
    Serve(f, {"TRACK C\n", reacollab::state::FormatTrackList({{kA, 0}, {kB, 0}, {kC, 0}})});
  }
  auto redo = f.AckSubmit(11);
  CHECK(f.OpFor(redo, "track", kC)["before_hash"].is_null());
  CHECK(f.project.State(kC) == "TRACK C\n");
}

TEST_CASE("restore: puts every changed object back to its state at that point") {
  Fixture f;
  f.PublishedHost();
  EditAndAck(f, "TRACK A v2\n", 7, "Edit A");
  f.Broadcast(8, "track", kB, "edit", "TRACK B v1\n", "TRACK B v2\n");
  f.Tick();

  f.engine.RestoreTo(6, "Published");
  f.Tick();
  auto reqs = f.t.Take("state.request");
  CHECK(reqs.size() == 1 && reqs[0]["seq"] == 6);
  json objects = json::array();
  for (const auto& [key, lo] : f.project.ReadAll()) {
    std::string h = Sha256Hex(lo.state);
    if (lo.object.type == "track") h = Sha256Hex(lo.object.id == kA ? "TRACK A v1\n" : "TRACK B v1\n");
    objects.push_back({{"object", Ref(lo.object.type, lo.object.id)}, {"hash", h}, {"seq", 1}});
  }
  f.Server({{"type", "state.result"}, {"id", reqs.at(0)["id"]}, {"v", 1}, {"seq", 6}, {"objects", objects}});
  for (int i = 0; i < 3; ++i) {
    f.Tick();
    f.GrantLocks();
    Serve(f, {"TRACK A v1\n", "TRACK B v1\n"});
  }
  auto sub = f.AckSubmit(9);
  CHECK(sub["ops"].size() == 2);
  CHECK(sub["label"] == "Restore to #6 (Published)");
  CHECK(f.OpFor(sub, "track", kA)["kind"] == "restore");
  CHECK(f.OpFor(sub, "track", kB)["before_hash"] == Sha256Hex("TRACK B v2\n"));
  CHECK(f.project.State(kA) == "TRACK A v1\n");
  CHECK(f.project.State(kB) == "TRACK B v1\n");
  // A restore is a change of mine: it can be undone.
  f.Tick();
  CHECK(f.engine.NextUndoLabel() == std::optional<std::string>("Restore to #6 (Published)"));
}

TEST_CASE("restore: refused while someone else holds a changed object") {
  Fixture f;
  f.PublishedHost();
  f.Broadcast(7, "track", kB, "edit", "TRACK B v1\n", "TRACK B v2\n");
  f.Server({{"type", "lock.changed"}, {"v", 1}, {"changes", json::array({{{"object", TrackRef(kB)}, {"holder", "other"}}})}});
  f.Tick();
  f.engine.RestoreTo(6, "");
  f.Tick();
  auto reqs = f.t.Take("state.request");
  json objects = json::array();
  for (const auto& [key, lo] : f.project.ReadAll()) {
    std::string h = Sha256Hex(lo.state);
    if (lo.object.id == kB) h = Sha256Hex("TRACK B v1\n");
    objects.push_back({{"object", Ref(lo.object.type, lo.object.id)}, {"hash", h}, {"seq", 1}});
  }
  f.Server({{"type", "state.result"}, {"id", reqs.at(0)["id"]}, {"v", 1}, {"seq", 6}, {"objects", objects}});
  for (int i = 0; i < 3; ++i) {
    f.Tick();
    Serve(f, {"TRACK B v1\n"});
  }
  CHECK(f.Told("Restoring the project did not go through: Other is editing track:" + kB));
  CHECK(f.t.Take("op.submit").empty());
}

TEST_CASE("render: rendered audio goes in a transaction of its own, after user edits") {
  Fixture f;
  f.PublishedHost();
  const std::string rs = reacollab::render::Format({std::string(64, '9'), {std::string(64, 'd'), "A.wav"}, 3, 48000, "me"});
  f.project.undoLabel = "Edit MIDI";
  f.project.Edit(kA, "TRACK A v2\n");
  f.project.renders[kA] = rs;
  f.Tick(0.05);
  f.Tick();
  auto sub = f.AckSubmit(7);
  CHECK(sub["ops"].size() == 1 && f.OpFor(sub, "track", kA)["kind"] == "edit");
  CHECK(sub["label"] == "Edit MIDI");
  f.Tick();
  CHECK(f.GrantLocks() == 1);  // the render object: an implicit lock, like other globals
  f.Tick();
  sub = f.AckSubmit(8);
  CHECK(sub["label"] == "Rendered audio");
  auto op = f.OpFor(sub, "render", kA);
  CHECK(op["kind"] == "create" && op["after_state"] == rs);
  CHECK(op["media_refs"].size() == 1 && op["media_refs"][0] == std::string(64, 'd'));
  f.Tick();
  // Not undoable, not a history row.
  CHECK(f.engine.NextUndoLabel() == std::optional<std::string>("Edit MIDI"));
  for (const auto& row : f.engine.History().Rows()) CHECK(row.label != "Rendered audio");
  // Server objects and cleanliness for the planner.
  bool sawRender = false;
  for (const auto& o : f.engine.ServerObjects())
    if (o.ref.type == "render") sawRender = o.state == rs;
  CHECK(sawRender);
  CHECK(f.engine.Clean(reacollab::proto::ObjectRef::Track(kA)));
  f.project.Edit(kA, "TRACK A v3\n");
  f.Tick(0.05);
  CHECK(!f.engine.Clean(reacollab::proto::ObjectRef::Track(kA)));  // changed here, not sent yet
  f.Tick();  // submitted, not acknowledged yet
  CHECK(!f.engine.Clean(reacollab::proto::ObjectRef::Track(kA)));
  f.AckSubmit(9);
  f.Tick();
  CHECK(f.engine.Clean(reacollab::proto::ObjectRef::Track(kA)));
}
