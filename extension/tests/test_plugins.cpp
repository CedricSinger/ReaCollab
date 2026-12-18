// Plugins (M7): FX in states, manifests, plugin data files, the transfer handshake.

#include <fstream>
#include <set>
#include <sstream>

#include "core/base64.h"
#include "core/fxfiles.h"
#include "core/plugin_sync.h"
#include "core/plugins.h"
#include "test.h"

using namespace reacollab;
using proto::json;

namespace {

std::string ReadFixture(const std::string& name) {
  std::ifstream f(std::string(REACOLLAB_FIXTURE_DIR) + "/" + name, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

const std::string kH1(64, 'a');
const std::string kH2(64, 'b');

}  // namespace

// ---------------------------------------------------------------------------
// FX in states and manifests
// ---------------------------------------------------------------------------

TEST_CASE("plugins: FX of a real track chunk") {
  const auto fx = plugins::ParseFx(ReadFixture("track_fx_closed.chunk"));
  CHECK(fx.size() == 1);
  if (fx.empty()) return;
  CHECK(fx[0].format == "VST");
  CHECK(fx[0].name == "ReaEQ (Cockos)");
  CHECK(fx[0].file == "reaeq.dll");
  CHECK(fx[0].guid == "{8BC3206F-2C98-4F8E-A55F-3893221665C9}");
  CHECK(fx[0].Display() == "VST: ReaEQ (Cockos)");
}

TEST_CASE("plugins: formats, instruments, JS, containers, input FX") {
  const std::string st =
      "<TRACK\n"
      "<FXCHAIN\n"
      "<VST \"VST3i: Surge XT (Surge Synth Team)\" \"Surge XT.vst3\" 0 \"\" 1{ABC} \"\"\n"
      "AAAA\n"
      ">\n"
      "FXID {G1}\n"
      "<JS utility/volume \"\"\n"
      "0 - -\n"
      ">\n"
      "FXID {G2}\n"
      "<CONTAINER Container \"\"\n"
      "<CLAP \"CLAP: Pro-Q 4 (FabFilter)\" com.fabfilter.pro-q.4 \"\"\n"
      ">\n"
      "FXID {G3}\n"
      ">\n"
      "FXID {GC}\n"
      ">\n"
      "<FXCHAIN_REC\n"
      "<AU \"AUi: DLSMusicDevice (Apple)\" \"\" \"\"\n"
      ">\n"
      "FXID {G4}\n"
      ">\n"
      ">\n";
  const auto fx = plugins::ParseFx(st);
  CHECK(fx.size() == 4);
  if (fx.size() != 4) return;
  CHECK(fx[0].format == "VST3" && fx[0].instrument && fx[0].name == "Surge XT (Surge Synth Team)" &&
        fx[0].file == "Surge XT.vst3" && fx[0].guid == "{G1}");
  CHECK(fx[1].format == "JS" && fx[1].file == "utility/volume" && fx[1].guid == "{G2}");
  CHECK(fx[2].format == "CLAP" && fx[2].file == "com.fabfilter.pro-q.4" && fx[2].guid == "{G3}");
  CHECK(fx[3].format == "AU" && fx[3].instrument && fx[3].guid == "{G4}");
}

TEST_CASE("plugins: manifest entries match FX across platforms") {
  const auto mac = plugins::EntryFromInstalled("VST3: Pro-Q 3 (FabFilter)", "/Library/Audio/Plug-Ins/VST3/FabFilter Pro-Q 3.vst3");
  CHECK(mac.format == "VST3" && mac.name == "Pro-Q 3 (FabFilter)" && mac.file == "FabFilter Pro-Q 3.vst3");
  const auto vst2 = plugins::EntryFromInstalled("VSTi: Dexed (Digital Suburban)", "C:\\VST\\Dexed.dll<1234>");
  CHECK(vst2.format == "VST" && vst2.instrument && vst2.file == "Dexed.dll");
  const auto js = plugins::EntryFromInstalled("JS: Volume Adjustment", "utility/volume");
  CHECK(js.format == "JS" && js.file == "utility/volume");

  plugins::FxUse a{"VST3", "Pro-Q 3 (FabFilter)", "FabFilter Pro-Q 3.vst3", "", false};
  CHECK(plugins::Matches(a, mac));
  plugins::FxUse renamed{"VST3", "Pro-Q 3", "FabFilter Pro-Q 3.vst3", "", false};
  CHECK(plugins::Matches(renamed, mac));  // by file
  plugins::FxUse otherFormat{"VST", "Pro-Q 3 (FabFilter)", "Pro-Q 3.dll", "", false};
  CHECK(!plugins::Matches(otherFormat, mac));
  plugins::FxUse dexedMac{"VST", "Dexed", "Dexed.vst", "", true};
  CHECK(plugins::Matches(dexedMac, vst2));  // .vst on macOS, .dll on Windows
  CHECK(plugins::Matches(plugins::FxUse{"JS", "Utility/Volume.jsfx", "Utility/Volume.jsfx", "", false}, js));
  CHECK(!plugins::Matches(plugins::FxUse{"JS", "utility/other", "utility/other", "", false}, js));
  CHECK(plugins::FileKey("C:\\VST\\Foo.vst3") == "foo");
  CHECK(plugins::FileKey("reaeq.vst.dylib") == "reaeq");
  CHECK(plugins::Find({mac, js}, a) != nullptr);
}

TEST_CASE("plugins: compatibility") {
  CHECK(plugins::Compatible("VST3", plugins::Platform(), plugins::Arch()));
  CHECK(plugins::Compatible("JS", "other-os", "other-arch"));
  CHECK(!plugins::Compatible("VST3", "other-os", plugins::Arch()));
  CHECK(plugins::IncompatibleReason("CLAP", plugins::Platform(), "other-arch").find("other-arch") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Base64, plugin data files
// ---------------------------------------------------------------------------

TEST_CASE("base64: round trip and errors") {
  for (const std::string s : std::vector<std::string>{"", "f", "fo", "foo", "foob", "fooba", "foobar", std::string("\0\xff\x10", 3)})
    CHECK(base64::Decode(base64::Encode(s)) == s);
  CHECK(base64::Encode("foobar") == "Zm9vYmFy");
  CHECK(base64::Decode("Zm9v\nYmE=") == std::string("fooba"));
  CHECK(!base64::Decode("Zm9v*"));
  CHECK(!base64::Decode("Zg==Zg=="));
}

TEST_CASE("fxfiles: registration value round trip and RCFXFILES line") {
  std::vector<fxfiles::Entry> e{{"{FX1}", kH1, "kick 1.wav", "C:\\My Samples\\kick 1.wav"},
                                {"{FX2}", kH2, "a;b|c%.wav", "/Users/me/it's \"here\"/a;b|c%.wav"}};
  const std::string v = fxfiles::Format(e);
  CHECK(v.find(' ') == std::string::npos && v.find('"') == std::string::npos && v.find('\'') == std::string::npos);
  CHECK(fxfiles::Parse(v) == e);
  CHECK(fxfiles::Parse("\"" + v + "\"") == e);  // quoted by REAPER
  CHECK(fxfiles::Parse("v2;x").empty());
  CHECK(fxfiles::Parse("v1;{FX}|nohash|a.wav|/a.wav").empty());
  CHECK(fxfiles::Format({}).empty());

  const std::string st = "<TRACK\nNAME A\n<FXCHAIN\n>\n>\n";
  const std::string with = fxfiles::Attach(st, v);
  CHECK(with == "<TRACK\nNAME A\n<FXCHAIN\n>\nRCFXFILES " + v + "\n>\n");
  CHECK(fxfiles::Value(with) == v);
  CHECK(fxfiles::Attach(with, v) == with);  // replaced, not added twice
  CHECK(fxfiles::Attach(with, "") == st);
  CHECK(fxfiles::Value(st).empty());
  const auto refs = fxfiles::Refs(with);
  CHECK(refs.size() == 2 && refs.at(kH1) == "kick 1.wav");
}

TEST_CASE("fxfiles: finding paths in plugin data") {
  const std::set<std::string> files = {"C:\\Samples\\kick 1.wav", "/Users/me/IR/hall.wav", "/Users/me/a&b.wav"};
  auto exists = [&](const std::string& p) { return files.count(p) > 0; };
  // UTF-8 inside binary, XML-escaped, JSON-escaped, UTF-16LE.
  std::string data = std::string("\x01\x02", 2) + "<s path=\"C:\\Samples\\kick 1.wav\" gain=\"1\"/>" + std::string(1, '\0');
  data += "{\"ir\":\"\\/Users\\/me\\/IR\\/hall.wav\"}";
  data += "<f v=\"/Users/me/a&amp;b.wav\"/>";
  CHECK(fxfiles::FindPaths(data, exists) == std::vector<std::string>(files.begin(), files.end()));
  std::string wide;
  for (char c : std::string("x C:\\Samples\\kick 1.wav y")) {
    wide += c;
    wide += '\0';
  }
  CHECK(fxfiles::FindPaths(std::string("\x05", 1) + wide, exists) == std::vector<std::string>{"C:\\Samples\\kick 1.wav"});
  CHECK(fxfiles::FindPaths("</Users/me/IR/hall.wav>", exists).empty());  // an XML end tag, not a path
  CHECK(fxfiles::FindPaths("nothing here /nope/x.wav", exists).empty());
}

TEST_CASE("fxfiles: rewriting text states") {
  const std::string from = "C:\\Samples\\kick.wav", to = "/Users/b/plugin-data/aa/kick.wav";
  auto r = fxfiles::RewritePath("<s path=\"C:\\Samples\\kick.wav\"/>", from, to);
  CHECK(r.status == fxfiles::RewriteStatus::Ok && r.data == "<s path=\"" + to + "\"/>");
  r = fxfiles::RewritePath("{\"p\":\"C:\\\\Samples\\\\kick.wav\"}", from, to);
  CHECK(r.status == fxfiles::RewriteStatus::Ok && r.data == "{\"p\":\"/Users/b/plugin-data/aa/kick.wav\"}");
  r = fxfiles::RewritePath("<f v=\"/a&amp;b.wav\"/>", "/a&b.wav", "/c&d.wav");
  CHECK(r.status == fxfiles::RewriteStatus::Ok && r.data == "<f v=\"/c&amp;d.wav\"/>");
  r = fxfiles::RewritePath(std::string("path=C:\\Samples\\kick.wav\n\0", 26), from, to);
  CHECK(r.status == fxfiles::RewriteStatus::Ok && r.data == "path=" + to + "\n" + std::string(1, '\0'));
  CHECK(fxfiles::RewritePath("other text", from, to).status == fxfiles::RewriteStatus::NotFound);
}

TEST_CASE("fxfiles: rewriting UTF-16LE text and JUCE binary XML; refusing other binary") {
  auto utf16 = [](const std::string& s) {
    std::string w;
    for (char c : s) {
      w += c;
      w += '\0';
    }
    return w;
  };
  const std::string from = "C:\\S\\a.wav", to = "D:\\T\\bb.wav";
  auto r = fxfiles::RewritePath(std::string("\xff\xfe", 2) + utf16("file=" + from) + std::string(2, '\0'), from, to);
  CHECK(r.status == fxfiles::RewriteStatus::Ok);
  CHECK(r.data == std::string("\xff\xfe", 2) + utf16("file=" + to) + std::string(2, '\0'));

  auto juce = [](const std::string& xml, const std::string& tail) {
    std::string d = "VC2!";
    const uint32_t n = uint32_t(xml.size() + 1);
    for (int k = 0; k < 4; ++k) d += char((n >> (8 * k)) & 0xFF);
    return d + xml + std::string(1, '\0') + tail;
  };
  const std::string tail("\x01\x02\x00\x03", 4);
  r = fxfiles::RewritePath(juce("<S file=\"" + from + "\"/>", tail), from, to);
  CHECK(r.status == fxfiles::RewriteStatus::Ok && r.data == juce("<S file=\"" + to + "\"/>", tail));

  const std::string binary = std::string("\x10\x00\x00\x00", 4) + from + std::string("\x00\x7f", 2);
  CHECK(fxfiles::RewritePath(binary, from, to).status == fxfiles::RewriteStatus::Unsupported);
  CHECK(fxfiles::Contains(binary, from));
  CHECK(fxfiles::Contains(std::string("\x01", 1) + utf16(from), from));
  CHECK(!fxfiles::Contains(binary, to));
}

// ---------------------------------------------------------------------------
// Protocol
// ---------------------------------------------------------------------------

TEST_CASE("protocol: plugin messages") {
  proto::UserManifest m{"", "macos", "arm64", {{"VST3", "Pro-Q 3", "/x/Pro-Q 3.vst3", "Pro-Q 3.vst3", "3.2", false}}};
  json j = json::parse(proto::MakePluginManifest("1", m));
  CHECK(j["type"] == "plugin.manifest" && j["platform"] == "macos" && j["plugins"][0]["version"] == "3.2");
  j["user_id"] = "u1";
  const auto back = proto::ParsePluginManifest(j);
  CHECK(back.userId == "u1" && back.plugins == m.plugins);

  j = json::parse(proto::MakePluginRequest("2", "r1", "u2", m.plugins[0]));
  CHECK(j["request_id"] == "r1" && j["to"] == "u2" && j["plugin"]["name"] == "Pro-Q 3");
  j = json::parse(proto::MakePluginOffer("3", "r1", {kH1, 1234, "VST3", "Pro-Q 3", "", "macos", "arm64"}));
  j["from"] = "u2";
  const auto offer = proto::ParsePluginMessage(j);
  CHECK(offer.requestId == "r1" && offer.from == "u2" && offer.package.hash == kH1 && offer.package.size == 1234);
  j = json::parse(proto::MakePluginDecline("4", "r1", "license"));
  CHECK(proto::ParsePluginMessage(j).reason == "license");
  CHECK(json::parse(proto::MakePluginReceived("5", "r1"))["type"] == "plugin.received");
  // Invalid UTF-8 from the file system does not throw.
  proto::PluginEntry bad{"VST", std::string("Bad\xff", 4), "", "", "", false};
  CHECK(!proto::MakePluginRequest("6", "r2", "u2", bad).empty());

  const auto w = proto::ParseWelcome(json{{"user_id", "me"}, {"manifests", json::array({{{"user_id", "u2"}, {"platform", "windows"}, {"arch", "x86_64"}, {"plugins", json::array()}}})}});
  CHECK(w.manifests.size() == 1 && w.manifests[0].platform == "windows");
}

// ---------------------------------------------------------------------------
// PluginSync
// ---------------------------------------------------------------------------

namespace {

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

struct FakeHost : PluginHost {
  std::vector<PackItem> files{{"/Library/Audio/Plug-Ins/VST3/Foo.vst3", "Foo.vst3"}};
  std::vector<std::pair<std::string, PackJob>> packs;
  std::vector<std::pair<std::string, std::string>> uploads;
  std::vector<std::string> downloads;
  std::vector<std::pair<std::string, std::string>> installs;
  std::vector<std::string> removed;
  int rescans = 0;
  std::vector<proto::PluginEntry> reloads;
  std::vector<PackItem> PluginFiles(const proto::PluginEntry&) override { return files; }
  void Pack(const std::string& job, const PackJob& j) override { packs.emplace_back(job, j); }
  void UploadPackage(const std::string& hash, const std::string& path) override { uploads.emplace_back(hash, path); }
  void DownloadPackage(const std::string& hash) override { downloads.push_back(hash); }
  void Install(const std::string& job, const std::string& path, const proto::PluginPackage&) override {
    installs.emplace_back(job, path);
  }
  void RemovePackage(const std::string& path) override { removed.push_back(path); }
  void Rescan(const proto::PluginEntry&) override { ++rescans; }
  void ReloadTracksUsing(const proto::PluginEntry& e) override { reloads.push_back(e); }
};

struct Side {
  Transport t;
  FakeHost host;
  double now = 10;
  SessionClient client{t, [this] { return now; }};
  PluginSync plugins{client, host, [this] { return now; }};

  explicit Side(const std::string& me, json manifests = json::array()) {
    client.SetListener(&plugins);
    client.Connect({"ws://h/ws", "demo", me, "pw", "", false, "", "0.7", "7.39"});
    client.OnOpen();
    auto hello = t.Take("hello").at(0);
    Server({{"type", "welcome"}, {"id", hello["id"]}, {"v", 1}, {"user_id", me}, {"token", "t"}, {"seq", 0},
            {"users", json::array({{{"id", "alice"}, {"name", "Alice"}, {"online", true}},
                                   {{"id", "bob"}, {"name", "Bob"}, {"online", true}},
                                   {{"id", "carol"}, {"name", "Carol"}, {"online", false}}})},
            {"locks", json::array()},
            {"manifests", manifests}});
  }
  void Server(const json& msg) { client.OnMessage(msg.dump()); }
  bool Told(const std::string& part) const {
    for (const auto& n : client.Notices())
      if (n.text.find(part) != std::string::npos) return true;
    return false;
  }
};

const char* kTrackWithFoo =
    "<TRACK\n<FXCHAIN\n<VST \"VST3: Foo (Acme)\" Foo.vst3 0 \"\" 1{X} \"\"\n>\nFXID {F1}\n"
    "<JS utility/volume \"\"\n>\nFXID {F2}\n>\n>\n";

json Manifest(const std::string& user, const std::string& platform, const std::string& arch, const std::string& version = "1.0") {
  return {{"user_id", user}, {"platform", platform}, {"arch", arch},
          {"plugins", json::array({{{"format", "VST3"}, {"name", "Foo (Acme)"}, {"file", "Foo.vst3"}, {"version", version}},
                                   {{"format", "JS"}, {"name", "Volume"}, {"ident", "utility/volume"}}})}};
}

void SetProject(Side& s, const std::string& state) {
  std::map<std::string, LocalObject> m;
  const auto ref = proto::ObjectRef::Track("{T1}");
  m[ref.Key()] = {ref, state};
  s.plugins.SetProjectStates(m);
}

}  // namespace

TEST_CASE("plugin sync: manifests are sent on connect; missing plugins list who has them") {
  Side bob("bob", json::array({Manifest("alice", plugins::Platform(), plugins::Arch()),
                               Manifest("carol", "other-os", "x")}));
  CHECK(bob.t.Take("plugin.manifest").empty());  // none yet
  SetProject(bob, kTrackWithFoo);
  CHECK(bob.plugins.Missing().empty());  // nothing known before the manifest is built
  bob.plugins.SetLocalManifest({"", "", "", {{"JS", "Volume", "utility/volume", "utility/volume", "", false}}});
  auto sent = bob.t.Take("plugin.manifest");
  CHECK(sent.size() == 1 && sent[0]["platform"] == plugins::Platform() && sent[0]["plugins"].size() == 1);

  const auto missing = bob.plugins.Missing();
  CHECK(missing.size() == 1);
  if (missing.empty()) return;
  CHECK(missing[0].fx.name == "Foo (Acme)" && missing[0].tracks == std::vector<std::string>{"{T1}"});
  CHECK(missing[0].owners.size() == 2);
  for (const auto& o : missing[0].owners) {
    if (o.userId == "alice") CHECK(o.online && o.incompatible.empty());
    if (o.userId == "carol") CHECK(!o.online && !o.incompatible.empty());
  }
  // A manifest arriving later is used too; the track gone: nothing missing.
  bob.Server({{"type", "plugin.manifest"}, {"v", 1}, {"user_id", "alice"}, {"platform", "macos"}, {"arch", "arm64"},
              {"plugins", json::array()}});
  CHECK(bob.client.Manifests().at("alice").plugins.empty());
  bob.plugins.SetProjectStates({});
  CHECK(bob.plugins.Missing().empty());
}

TEST_CASE("plugin sync: version differences") {
  Side bob("bob", json::array({Manifest("alice", "macos", "arm64", "2.0")}));
  SetProject(bob, kTrackWithFoo);
  bob.plugins.SetLocalManifest({"", "", "", {{"VST3", "Foo (Acme)", "", "Foo.vst3", "1.0", false}}});
  const auto w = bob.plugins.VersionWarnings();
  CHECK(w.size() == 1 && w[0].mine == "1.0" && w[0].others.size() == 1 && w[0].others[0].second == "2.0");
}

TEST_CASE("plugin sync: request, offer, install") {
  Side bob("bob", json::array({Manifest("alice", plugins::Platform(), plugins::Arch())}));
  Side alice("alice");
  alice.plugins.SetLocalManifest({"", "", "", {{"VST3", "Foo (Acme)", "/p/Foo.vst3", "Foo.vst3", "1.0", false}}});
  SetProject(bob, kTrackWithFoo);
  bob.plugins.SetLocalManifest({"", "", "", {}});

  const auto missing = bob.plugins.Missing();
  CHECK(!missing.empty());
  if (missing.empty()) return;
  const std::string id = bob.plugins.Request(missing[0].fx, "alice");
  CHECK(!id.empty());
  CHECK(bob.plugins.Request(missing[0].fx, "alice") == id);  // already asked
  auto req = bob.t.Take("plugin.request");
  CHECK(req.size() == 1 && req[0]["to"] == "alice" && req[0]["plugin"]["file"] == "Foo.vst3");
  CHECK(bob.plugins.FindTransfer(id)->state == TransferState::Waiting);

  // The owner is asked; nothing happens without Send().
  alice.Server({{"type", "plugin.request"}, {"v", 1}, {"request_id", id}, {"from", "bob"}, {"plugin", req[0]["plugin"]}});
  CHECK(alice.Told("Bob asks you for the plugin Foo (Acme)"));
  const Transfer* at = alice.plugins.FindTransfer(id);
  CHECK(at && at->state == TransferState::Asked && at->files.size() == 1);
  CHECK(alice.host.packs.empty());
  alice.plugins.Send(id, {"/Users/a/Presets"});
  CHECK(alice.host.packs.size() == 1 && alice.host.packs[0].second.extras.size() == 1);
  alice.plugins.OnPacked(id, Packed{kH1, 5000, "/tmp/p.zip"}, "");
  CHECK(alice.host.uploads.size() == 1 && alice.host.uploads[0].first == kH1);
  CHECK(alice.t.Take("plugin.offer").empty());  // only once uploaded
  alice.plugins.OnPackageUploaded(kH1, true);
  auto offer = alice.t.Take("plugin.offer");
  CHECK(offer.size() == 1 && offer[0]["package"]["hash"] == kH1 && offer[0]["package"]["platform"] == plugins::Platform());
  CHECK(alice.plugins.FindTransfer(id)->state == TransferState::Sent);

  // The requester decides to install.
  json o = offer[0];
  o["from"] = "alice";
  bob.Server(o);
  CHECK(bob.plugins.FindTransfer(id)->state == TransferState::Offered);
  CHECK(bob.host.downloads.empty());
  bob.plugins.Accept(id);
  CHECK(bob.host.downloads == std::vector<std::string>{kH1});
  bob.plugins.OnPackageDownloaded(kH1, "/dl/p.zip");
  CHECK(bob.host.installs.size() == 1 && bob.host.installs[0].second == "/dl/p.zip");
  bob.plugins.OnInstalled(id, true, "~/Library/Audio/Plug-Ins/VST3");
  CHECK(bob.plugins.FindTransfer(id)->state == TransferState::Installed);
  CHECK(bob.host.reloads.size() == 1 && bob.host.reloads[0].name == bob.plugins.FindTransfer(id)->plugin.name);
  CHECK(bob.host.rescans == 1 && bob.host.removed == std::vector<std::string>{"/dl/p.zip"});
  auto rec = bob.t.Take("plugin.received");
  CHECK(rec.size() == 1 && rec[0]["request_id"] == id);

  alice.Server({{"type", "plugin.received"}, {"v", 1}, {"request_id", id}, {"from", "bob"}});
  CHECK(alice.plugins.FindTransfer(id)->state == TransferState::Received);
  CHECK(alice.host.removed == std::vector<std::string>{"/tmp/p.zip"});
  alice.plugins.Dismiss(id);
  CHECK(!alice.plugins.FindTransfer(id));
}

TEST_CASE("plugin sync: refusals, declines and failures") {
  Side bob("bob", json::array({Manifest("alice", "other-os", plugins::Arch()), Manifest("carol", plugins::Platform(), plugins::Arch())}));
  SetProject(bob, kTrackWithFoo);
  bob.plugins.SetLocalManifest({"", "", "", {}});
  const auto fx = bob.plugins.Missing().at(0).fx;
  CHECK(bob.plugins.Request(fx, "alice").empty());  // incompatible
  CHECK(bob.Told("cannot be used here"));
  CHECK(bob.plugins.Request(fx, "nobody").empty());
  CHECK(bob.t.Take("plugin.request").empty());

  // The server refuses (carol is offline).
  const std::string id = bob.plugins.Request(fx, "carol");
  auto req = bob.t.Take("plugin.request");
  bob.Server({{"type", "error"}, {"v", 1}, {"id", req.at(0)["id"]}, {"code", "not_found"}, {"message", "that user is not online"}});
  CHECK(bob.plugins.FindTransfer(id)->state == TransferState::Failed);
  CHECK(bob.plugins.FindTransfer(id)->message == "that user is not online");

  // Declined by the owner.
  const std::string id2 = bob.plugins.Request(fx, "carol");
  CHECK(id2 != id);
  bob.Server({{"type", "plugin.decline"}, {"v", 1}, {"request_id", id2}, {"from", "carol"}, {"reason", "license"}});
  CHECK(bob.plugins.FindTransfer(id2)->state == TransferState::Declined);
  CHECK(bob.Told("Carol declined your request for Foo (Acme): license"));
  // A decline from someone else is ignored.
  const std::string id3 = bob.plugins.Request(fx, "carol");
  bob.Server({{"type", "plugin.decline"}, {"v", 1}, {"request_id", id3}, {"from", "alice"}});
  CHECK(bob.plugins.FindTransfer(id3)->state == TransferState::Waiting);

  // An offer larger than the limit is shown but not installed.
  bob.plugins.SetMaxPackageSize(1000);
  bob.Server({{"type", "plugin.offer"}, {"v", 1}, {"request_id", id3}, {"from", "carol"},
              {"package", {{"hash", kH2}, {"size", 5000}, {"format", "VST3"}, {"name", "Foo (Acme)"},
                           {"platform", plugins::Platform()}, {"arch", plugins::Arch()}}}});
  CHECK(bob.plugins.FindTransfer(id3)->message.find("larger") != std::string::npos);
  bob.plugins.Accept(id3);
  CHECK(bob.host.downloads.empty() && bob.plugins.FindTransfer(id3)->state == TransferState::Failed);

  // An install that fails tells the owner (and the server drops the package).
  bob.plugins.SetMaxPackageSize(1 << 20);
  const std::string id4 = bob.plugins.Request(fx, "carol");
  bob.Server({{"type", "plugin.offer"}, {"v", 1}, {"request_id", id4}, {"from", "carol"},
              {"package", {{"hash", kH2}, {"size", 5000}, {"format", "VST3"}, {"name", "Foo (Acme)"},
                           {"platform", plugins::Platform()}, {"arch", plugins::Arch()}}}});
  bob.plugins.Accept(id4);
  bob.plugins.OnPackageDownloaded(kH2, "/dl/x.zip");
  bob.t.Take("plugin.decline");
  bob.plugins.OnInstalled(id4, false, "already exists: /x/Foo.vst3");
  auto dec = bob.t.Take("plugin.decline");
  CHECK(dec.size() == 1 && dec[0]["reason"].get<std::string>().find("already exists") != std::string::npos);
  CHECK(bob.host.removed == std::vector<std::string>{"/dl/x.zip"} && bob.host.rescans == 0);

  // Owner side: files not found; packing failed; requester discarded.
  Side alice("alice");
  alice.host.files.clear();
  alice.Server({{"type", "plugin.request"}, {"v", 1}, {"request_id", "r1"}, {"from", "bob"},
                {"plugin", {{"format", "VST3"}, {"name", "Foo (Acme)"}}}});
  CHECK(!alice.plugins.FindTransfer("r1")->message.empty());
  alice.plugins.Send("r1", {});
  CHECK(alice.plugins.FindTransfer("r1")->state == TransferState::Failed && alice.t.Take("plugin.decline").size() == 1);
  alice.host.files = {{"/p/Foo.vst3", "Foo.vst3"}};
  alice.Server({{"type", "plugin.request"}, {"v", 1}, {"request_id", "r2"}, {"from", "bob"},
                {"plugin", {{"format", "VST3"}, {"name", "Foo (Acme)"}}}});
  alice.plugins.Send("r2", {});
  alice.plugins.OnPacked("r2", std::nullopt, "disk full");
  CHECK(alice.plugins.FindTransfer("r2")->state == TransferState::Failed);
  alice.Server({{"type", "plugin.request"}, {"v", 1}, {"request_id", "r3"}, {"from", "bob"},
                {"plugin", {{"format", "VST3"}, {"name", "Foo (Acme)"}}}});
  alice.plugins.Decline("r3", "not now");
  auto d = alice.t.Take("plugin.decline");
  CHECK(d.size() >= 1 && d.back()["reason"] == "not now");
  CHECK(alice.plugins.FindTransfer("r3")->state == TransferState::Declined);

  // A new session forgets everything.
  alice.client.Disconnect();
  CHECK(alice.plugins.Transfers().empty());
}

TEST_CASE("plugin sync: sizes and JSFX keys") {
  CHECK(FormatSize(333) == "333 bytes");
  CHECK(FormatSize(40 * 1024) == "40 KB");
  CHECK(FormatSize(uint64_t(3) * 1024 * 1024 + 200 * 1024) == "3.2 MB");
  CHECK(FormatSize(uint64_t(3) << 30) == "3.0 GB");
  CHECK(plugins::JsKey("ReaCollabTest\\Tone.JSFX") == plugins::JsKey("reacollabtest/tone"));
  CHECK(TransferActive(TransferState::Asked));
  CHECK(!TransferActive(TransferState::Installed));
}
