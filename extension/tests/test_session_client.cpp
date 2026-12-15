#include "core/session_client.h"
#include "core/url.h"
#include "test.h"

using reacollab::ConnState;
using reacollab::SessionClient;
using reacollab::proto::json;

namespace {

const std::string kT1 = "{00000000-0000-0000-0000-000000000001}";
const std::string kT2 = "{00000000-0000-0000-0000-000000000002}";

struct FakeTransport : reacollab::Transport {
  std::vector<std::string> opened;
  int closes = 0;
  std::vector<json> sent;

  void Open(const std::string& url) override { opened.push_back(url); }
  void Close() override { ++closes; }
  void Send(const std::string& text) override { sent.push_back(json::parse(text)); }

  // Messages of a type sent since the last call to Take().
  std::vector<json> Take(const std::string& type) {
    std::vector<json> out, rest;
    for (auto& m : sent) (m["type"] == type ? out : rest).push_back(m);
    sent = rest;
    return out;
  }
};

struct Fixture {
  FakeTransport t;
  double now = 100;
  SessionClient c{t, [this] { return now; }};

  void Advance(double s) {
    now += s;
    c.Tick();
  }

  void Server(const json& msg) { c.OnMessage(msg.dump()); }

  json User(const std::string& id, const std::string& name, bool online = true) {
    return {{"id", id}, {"name", name}, {"color", "#e6194b"}, {"online", online}};
  }

  void ConnectAs(const std::string& userId, json locks = json::array()) {
    c.Connect({"ws://h:8740/ws", "demo", "Alice", "pw", "", true, "", "0.2", "7.39"});
    c.OnOpen();
    auto hello = t.Take("hello");
    CHECK(hello.size() == 1);
    Server({{"type", "welcome"}, {"id", hello.at(0)["id"]}, {"v", 1}, {"user_id", userId},
            {"token", "tok-" + userId}, {"seq", 7},
            {"users", json::array({User(userId, "Alice"), User("bob", "Bob")})},
            {"locks", locks}});
  }

  json TrackRef(const std::string& guid) { return {{"type", "track"}, {"id", guid}}; }
};

}  // namespace

TEST_CASE("url normalization") {
  using reacollab::NormalizeServerUrl;
  CHECK(NormalizeServerUrl("homeserver")->ws == "ws://homeserver:8740/ws");
  CHECK(NormalizeServerUrl(" homeserver:9000 ")->ws == "ws://homeserver:9000/ws");
  CHECK(NormalizeServerUrl("ws://10.0.0.2:9000/ws")->ws == "ws://10.0.0.2:9000/ws");
  CHECK(NormalizeServerUrl("https://collab.example.com")->ws == "wss://collab.example.com/ws");
  CHECK(NormalizeServerUrl("https://collab.example.com")->http == "https://collab.example.com");
  CHECK(NormalizeServerUrl("[::1]")->ws == "ws://[::1]:8740/ws");
  CHECK(NormalizeServerUrl("[::1]:9000")->ws == "ws://[::1]:9000/ws");
  CHECK(!NormalizeServerUrl("ftp://x"));
  CHECK(!NormalizeServerUrl("   "));
}

TEST_CASE("handshake: hello with password, welcome fills state") {
  Fixture f;
  f.c.Connect({"ws://h:8740/ws", "demo", "Alice", "pw", "#123456", true, "adm", "0.2", "7.39"});
  CHECK(f.c.State() == ConnState::Connecting);
  CHECK(f.t.opened.size() == 1 && f.t.opened[0] == "ws://h:8740/ws");
  f.c.OnOpen();
  auto hello = f.t.Take("hello");
  CHECK(hello.size() == 1);
  CHECK(hello[0]["password"] == "pw" && hello[0]["create"] == true && hello[0]["create_password"] == "adm");
  CHECK(hello[0]["user_name"] == "Alice" && hello[0]["v"] == 1 && !hello[0].contains("token"));

  f.Server({{"type", "welcome"}, {"id", hello[0]["id"]}, {"v", 1}, {"user_id", "u1"}, {"token", "tok"},
            {"seq", 3}, {"users", json::array({f.User("u1", "Alice"), f.User("bob", "Bob", false)})},
            {"locks", json::array({{{"object", f.TrackRef(kT2)}, {"holder", "bob"}}})}});
  CHECK(f.c.State() == ConnState::Connected);
  CHECK(f.c.UserId() == "u1" && f.c.Seq() == 3 && f.c.Users().size() == 2);
  CHECK(f.c.LockHolder(reacollab::proto::ObjectRef::Track(kT2)) == std::optional<std::string>("bob"));
}

TEST_CASE("wrong password fails without retry") {
  Fixture f;
  f.c.Connect({"ws://h/ws", "demo", "Alice", "bad"});
  f.c.OnOpen();
  auto hello = f.t.Take("hello");
  f.Server({{"type", "error"}, {"id", hello[0]["id"]}, {"v", 1}, {"code", "auth_failed"}, {"message", "wrong password"}});
  CHECK(f.c.State() == ConnState::Failed);
  CHECK(f.c.Status().find("wrong password") != std::string::npos);
  f.Advance(60);
  CHECK(f.t.opened.size() == 1);
}

TEST_CASE("unreachable server before first welcome fails") {
  Fixture f;
  f.c.Connect({"ws://h/ws", "demo", "Alice", "pw"});
  f.c.OnClosed("connection refused");
  CHECK(f.c.State() == ConnState::Failed);
  CHECK(f.c.Status().find("connection refused") != std::string::npos);
}

TEST_CASE("selecting tracks requests locks; deselecting releases after grace") {
  Fixture f;
  f.ConnectAs("u1");
  f.c.SetSelectedTracks({kT1});
  auto req = f.t.Take("lock.request");
  CHECK(req.size() == 1 && req[0]["objects"].size() == 1 && req[0]["objects"][0]["id"] == kT1);
  CHECK(f.c.IsLockPending(reacollab::proto::ObjectRef::Track(kT1)));

  // Selecting again while pending does not send a duplicate request.
  f.c.SetSelectedTracks({kT1, kT1});
  CHECK(f.t.Take("lock.request").empty());

  f.Server({{"type", "lock.result"}, {"id", req[0]["id"]}, {"v", 1},
            {"granted", json::array({f.TrackRef(kT1)})}, {"denied", json::array()}});
  CHECK(f.c.HoldsLock(reacollab::proto::ObjectRef::Track(kT1)));

  f.c.SetSelectedTracks({});
  f.Advance(1.0);
  CHECK(f.t.Take("lock.release").empty());
  CHECK(f.c.HoldsLock(reacollab::proto::ObjectRef::Track(kT1)));  // still within grace

  // Reselecting within the grace period keeps the lock.
  f.c.SetSelectedTracks({kT1});
  f.Advance(3.0);
  CHECK(f.t.Take("lock.release").empty());
  CHECK(f.t.Take("lock.request").empty());

  f.c.SetSelectedTracks({});
  f.Advance(2.5);
  auto rel = f.t.Take("lock.release");
  CHECK(rel.size() == 1 && rel[0]["objects"][0]["id"] == kT1);
  CHECK(!f.c.LockHolder(reacollab::proto::ObjectRef::Track(kT1)));
}

TEST_CASE("denied lock: notice, then auto-acquire when freed") {
  Fixture f;
  f.ConnectAs("u1");
  f.c.SetSelectedTracks({kT1});
  auto req = f.t.Take("lock.request");
  f.Server({{"type", "lock.result"}, {"id", req[0]["id"]}, {"v", 1}, {"granted", json::array()},
            {"denied", json::array({{{"object", f.TrackRef(kT1)}, {"holder", "bob"}}})}});
  CHECK(!f.c.HoldsLock(reacollab::proto::ObjectRef::Track(kT1)));
  CHECK(f.c.Notices().size() == 1 && f.c.Notices().back().holderName == "Bob");

  // While Bob holds it, no new requests.
  f.Advance(1);
  CHECK(f.t.Take("lock.request").empty());

  f.Server({{"type", "lock.changed"}, {"v", 1}, {"changes", json::array({{{"object", f.TrackRef(kT1)}, {"holder", ""}}})}});
  req = f.t.Take("lock.request");
  CHECK(req.size() == 1 && req[0]["objects"][0]["id"] == kT1);
}

TEST_CASE("selecting a track known to be locked gives a notice without a request") {
  Fixture f;
  f.ConnectAs("u1", json::array({{{"object", f.TrackRef(kT1)}, {"holder", "bob"}}}));
  f.c.SetSelectedTracks({kT1});
  CHECK(f.t.Take("lock.request").empty());
  CHECK(f.c.Notices().size() == 1 && f.c.Notices().back().holderName == "Bob");
  f.c.SetSelectedTracks({kT1, kT2});  // kT1 stays selected: no second notice
  CHECK(f.c.Notices().size() == 1);
}

TEST_CASE("heartbeat, server timeout and reconnect with token") {
  Fixture f;
  f.ConnectAs("u1");
  f.Advance(5.1);
  CHECK(f.t.Take("ping").size() == 1);
  f.Server({{"type", "pong"}, {"v", 1}});

  f.Advance(5.1);
  f.Advance(5.1);
  f.Advance(5.1);  // > 15 s since the last pong
  CHECK(f.c.State() == ConnState::Reconnecting);
  CHECK(f.t.closes == 1);

  f.Advance(1.1);  // first backoff is 1 s
  CHECK(f.t.opened.size() == 2);
  f.c.OnOpen();
  auto hello = f.t.Take("hello");
  CHECK(hello.size() == 1 && hello[0]["token"] == "tok-u1" && !hello[0].contains("password"));
}

TEST_CASE("expired token falls back to the password") {
  Fixture f;
  f.ConnectAs("u1");
  f.c.OnClosed("network down");
  f.Advance(1.1);
  f.c.OnOpen();
  auto hello = f.t.Take("hello");
  f.Server({{"type", "error"}, {"id", hello[0]["id"]}, {"v", 1}, {"code", "auth_failed"}});
  CHECK(f.c.State() == ConnState::Reconnecting);
  f.Advance(0.01);
  CHECK(f.t.opened.size() == 3);
  f.c.OnOpen();
  hello = f.t.Take("hello");
  CHECK(hello.size() == 1 && hello[0]["password"] == "pw" && !hello[0].contains("token"));
}

TEST_CASE("reconnect: kept locks not selected anymore are released") {
  Fixture f;
  f.ConnectAs("u1", json::array({{{"object", f.TrackRef(kT2)}, {"holder", "u1"}}}));
  CHECK(f.c.HoldsLock(reacollab::proto::ObjectRef::Track(kT2)));
  f.Advance(2.5);
  auto rel = f.t.Take("lock.release");
  CHECK(rel.size() == 1 && rel[0]["objects"][0]["id"] == kT2);
}

TEST_CASE("users and presence") {
  Fixture f;
  f.ConnectAs("u1");
  f.Server({{"type", "user.left"}, {"v", 1}, {"user", f.User("bob", "Bob", false)}});
  CHECK(!f.c.FindUser("bob")->online);
  f.Server({{"type", "user.joined"}, {"v", 1}, {"user", f.User("carol", "Carol")}});
  CHECK(f.c.Users().size() == 3);
  f.Server({{"type", "presence"}, {"v", 1}, {"user_id", "carol"}, {"play_state", "playing"}, {"cursor", 4.5}});
  CHECK(f.c.FindUser("carol")->presence->playState == "playing");

  f.t.Take("presence");
  f.c.SetPresence({"playing", 1.0, {}});
  f.Advance(0.3);
  f.c.SetPresence({"playing", 1.1, {}});
  f.c.SetPresence({"playing", 1.2, {}});
  f.Advance(0.05);  // rate limited
  CHECK(f.t.Take("presence").size() == 1);
  f.Advance(0.3);
  auto p = f.t.Take("presence");
  CHECK(p.size() == 1 && p[0]["cursor"] == 1.2);
}

TEST_CASE("disconnect releases held locks") {
  Fixture f;
  f.ConnectAs("u1", json::array({{{"object", f.TrackRef(kT1)}, {"holder", "u1"}}}));
  f.c.Disconnect();
  auto rel = f.t.Take("lock.release");
  CHECK(rel.size() == 1);
  CHECK(f.c.State() == ConnState::Disconnected && f.t.closes == 1);
}
