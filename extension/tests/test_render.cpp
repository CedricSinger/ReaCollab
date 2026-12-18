// Remote rendering (ARCHITECTURE.md §12.5): render objects, planning, RenderSync.

#include <map>
#include <set>

#include "core/chunk.h"
#include "core/render.h"
#include "core/render_sync.h"
#include "core/sha256.h"
#include "test.h"

using namespace reacollab;

namespace {

const std::string kA = "{00000000-0000-0000-0000-00000000000A}";
const std::string kB = "{00000000-0000-0000-0000-00000000000B}";
const std::string kGone = "{00000000-0000-0000-0000-0000000000FF}";

std::string H(char c) { return std::string(64, c); }

std::string SynthTrack(const std::string& extra = "", bool mute = false) {
  return std::string("<TRACK\nNAME Synth\nMUTESOLO ") + (mute ? "1" : "0") + " 0 0\n" + extra +
         "<FXCHAIN\n<VST \"VST3i: Thing (Someone)\" Thing.vst3 0 \"\" 1{ABC} \"\"\nAAAA\n>\nFXID {F1}\n"
         "<VST \"VST: ReaEQ (Cockos)\" reaeq.dll 0 \"\" 1919247729\nBBBB\n>\nFXID {F2}\n>\n>\n";
}

proto::UserManifest Manifest(bool thing) {
  proto::UserManifest m;
  m.platform = "macos";
  m.arch = "arm64";
  m.plugins.push_back({"VST", "ReaEQ (Cockos)", "reaeq.dll", "reaeq.dll", "", false});
  if (thing) m.plugins.push_back({"VST3", "Thing (Someone)", "Thing.vst3", "Thing.vst3", "1.0", true});
  return m;
}

render::Render SomeRender(const std::string& input, const std::string& by = "alice") {
  return {input, {H('d'), "Synth.wav"}, 12.5, 48000, by};
}

// alice and carol have Thing, bob does not. Track A uses it, track B only REAPER's own FX.
render::PlanInput Inputs(const std::string& me) {
  render::PlanInput in;
  in.me = me;
  in.online = {"alice", "bob", "carol"};
  in.manifests = {{"alice", Manifest(true)}, {"bob", Manifest(false)}, {"carol", Manifest(true)}};
  in.tracks[kA] = {SynthTrack(), H('a'), ""};
  in.tracks[kB] = {"<TRACK\nNAME Drums\n<FXCHAIN\n<VST \"VST: ReaEQ (Cockos)\" reaeq.dll 0 \"\" 1\n>\n>\n>\n", H('b'), ""};
  in.tempoHash = H('t');
  return in;
}

}  // namespace

TEST_CASE("render: objects round trip and carry their audio as media") {
  const auto r = SomeRender(H('9'));
  const std::string st = render::Format(r);
  CHECK(render::Parse(st) == std::optional<render::Render>(r));
  const auto refs = chunk::MediaRefs(st);
  CHECK(refs.size() == 1 && refs.count(H('d')) && refs.at(H('d')) == "Synth.wav");
  CHECK(!render::Parse("<TRACK\n>\n"));
  CHECK(!render::Parse("<RENDER\nINPUT x\nLENGTH 1\n>\n"));  // no audio, bad input
  CHECK(render::Ref(kA).type == "render" && render::IsRender(render::Ref(kA)));
}

TEST_CASE("render: senders, mute and the input hash") {
  const std::string st = SynthTrack("AUXRECV {S2} 0 1 0 0 0 0 0 0 -1:U 0 -1 ''\nAUXRECV {S1} 0 1\n", true);
  CHECK((render::Senders(st) == std::vector<std::string>{"{S1}", "{S2}"}));
  CHECK(render::Muted(st) == std::optional<bool>(true));
  const std::string unmuted = render::WithMute(st, false);
  CHECK(render::Muted(unmuted) == std::optional<bool>(false));
  CHECK(unmuted.find("MUTESOLO 0 0 0\n") != std::string::npos);
  CHECK(render::WithMute(unmuted, true) == st);
  // Only the track's own MUTESOLO counts, not one in a nested block.
  const std::string nested = "<TRACK\n<X\nMUTESOLO 1 0 0\n>\nMUTESOLO 0 0 0\n>\n";
  CHECK(render::Muted(nested) == std::optional<bool>(false));
  CHECK(render::WithMute(nested, true) == "<TRACK\n<X\nMUTESOLO 1 0 0\n>\nMUTESOLO 1 0 0\n>\n");
  CHECK(!render::Muted("<TRACK\n>\n"));

  const auto h1 = render::InputHash(H('a'), H('t'), {{"{S1}", H('1')}});
  CHECK(h1 == render::InputHash(H('a'), H('t'), {{"{S1}", H('1')}}));
  CHECK(h1 != render::InputHash(H('a'), H('t'), {{"{S1}", H('2')}}));
  CHECK(h1 != render::InputHash(H('a'), H('u'), {{"{S1}", H('1')}}));
  CHECK(h1 != render::InputHash(H('b'), H('t'), {{"{S1}", H('1')}}));
}

TEST_CASE("render: plan - who needs it, who renders, what plays here") {
  auto in = Inputs("bob");
  auto plan = render::MakePlan(in);
  CHECK(plan.tracks.size() == 1);  // B: everyone has ReaEQ
  const render::TrackPlan* a = plan.Find(kA);
  CHECK(a != nullptr);
  if (!a) return;
  CHECK(a->needers == std::vector<std::string>{"bob"});
  CHECK(a->renderer == "alice");  // no last editor known: smallest capable id
  CHECK(a->MissingHere() && a->missingHere.size() == 1 && a->missingHere[0].name == "Thing (Someone)");
  CHECK(a->status == render::Status::Waiting);
  CHECK(!a->sharedMute);
  CHECK(plan.toRender.empty());  // bob cannot render

  // The last editor renders when they can.
  in.tracks[kA].lastAuthor = "carol";
  CHECK(render::MakePlan(in).Find(kA)->renderer == "carol");
  in.tracks[kA].lastAuthor = "bob";  // cannot: falls back
  CHECK(render::MakePlan(in).Find(kA)->renderer == "alice");

  // Alice's view: she renders it.
  auto alice = render::MakePlan(Inputs("alice"));
  CHECK(alice.toRender == std::vector<std::string>{kA});
  CHECK(!alice.Find(kA)->MissingHere());

  // A current render plays; a stale one is being updated.
  const std::string input = plan.Find(kA)->input;
  in.renders[kA] = SomeRender(input);
  plan = render::MakePlan(in);
  CHECK(plan.Find(kA)->status == render::Status::Current);
  CHECK(plan.Find(kA)->render && plan.Find(kA)->render->audio.hash == H('d'));
  auto aliceIn = Inputs("alice");
  aliceIn.renders[kA] = SomeRender(input);
  CHECK(render::MakePlan(aliceIn).toRender.empty());
  in.tracks[kA].state = SynthTrack("VOLPAN 0.5 0 -1 -1 1\n", true);  // fader and mute: same sound
  CHECK(render::MakePlan(in).Find(kA)->status == render::Status::Current);
  in.tracks[kA].state = SynthTrack("<ITEM\nPOSITION 1\n>\n");  // the track changed
  plan = render::MakePlan(in);
  CHECK(plan.Find(kA)->status == render::Status::Updating);
  CHECK(plan.Find(kA)->input != input);
  in.tempoHash = H('u');
  CHECK(render::MakePlan(in).Find(kA)->input != plan.Find(kA)->input);

  // Nobody online can render it.
  in.online = {"bob"};
  plan = render::MakePlan(in);
  CHECK(plan.Find(kA)->status == render::Status::NoRenderer && plan.Find(kA)->renderer.empty());
  in.renders.clear();
  CHECK(render::MakePlan(in).Find(kA)->status == render::Status::NoRenderer);

  // Nobody online needs it: no plan for the track.
  auto noNeed = Inputs("alice");
  noNeed.online = {"alice", "carol"};
  CHECK(render::MakePlan(noNeed).tracks.empty());
  // Users without a manifest neither need nor render.
  noNeed.online.insert("dave");
  CHECK(render::MakePlan(noNeed).tracks.empty());
}

TEST_CASE("render: plan - senders, mute and renders of deleted tracks") {
  auto in = Inputs("alice");
  in.tracks[kA].state = SynthTrack("AUXRECV " + kB + " 0 1\n", true);
  const std::string before = render::MakePlan(in).Find(kA)->input;
  CHECK(render::MakePlan(in).Find(kA)->sharedMute);
  in.tracks[kB].hash = H('c');  // the sender changed
  CHECK(render::MakePlan(in).Find(kA)->input != before);

  in.renders[kGone] = SomeRender(H('x'));
  CHECK(render::MakePlan(in).toDelete == std::vector<std::string>{kGone});  // alice: smallest online id
  in.me = "carol";
  CHECK(render::MakePlan(in).toDelete.empty());
}

namespace {

struct FakeCtx : RenderContext {
  bool ready = true;
  render::PlanInput in;
  std::set<std::string> dirty;  // object keys that are not clean
  bool Ready() const override { return ready; }
  render::PlanInput Inputs() const override { return in; }
  bool Clean(const proto::ObjectRef& o) const override { return !dirty.count(o.Key()); }
};

struct FakeHost : RenderHost {
  std::vector<std::pair<std::string, std::string>> renders;  // job, guid
  std::map<std::string, media::Ref> refs;                    // path -> ref once hashed
  std::set<std::string> unreadable;
  std::map<std::string, std::optional<std::string>> written;
  std::vector<render::TrackPlan> shown;
  int showCalls = 0;
  void RenderTrack(const std::string& job, const std::string& guid) override { renders.emplace_back(job, guid); }
  std::optional<media::Ref> FileRef(const std::string& path, bool& pending) override {
    pending = false;
    if (auto it = refs.find(path); it != refs.end()) return it->second;
    pending = !unreadable.count(path);
    return std::nullopt;
  }
  void SetRender(const std::string& guid, const std::optional<std::string>& state) override { written[guid] = state; }
  void ShowRenders(const std::vector<render::TrackPlan>& t) override {
    shown = t;
    ++showCalls;
  }
};

struct RenderFixture {
  double now = 100;
  FakeCtx ctx;
  FakeHost host;
  RenderSync sync{ctx, host, [this] { return now; }};
  void Tick(double dt = 1) {
    now += dt;
    sync.Tick();
  }
};

}  // namespace

TEST_CASE("render sync: the renderer renders once the track is quiet, then publishes") {
  RenderFixture f;
  f.ctx.in = Inputs("alice");
  f.Tick();
  CHECK(f.host.renders.empty());  // the input was just seen
  CHECK(f.host.showCalls == 1 && f.host.shown.empty());  // alice plays everything herself
  f.Tick();
  f.Tick();
  CHECK(f.host.renders.empty());
  f.Tick();  // quiet for 3 s
  CHECK(f.host.renders.size() == 1 && f.host.renders[0].second == kA);
  CHECK(f.sync.Rendering() == kA);
  f.sync.OnRendered(f.host.renders[0].first, std::string("/r/a.wav"), 12.5, 48000, "");
  f.Tick();
  CHECK(f.host.written.empty());  // being hashed
  f.host.refs["/r/a.wav"] = {H('e'), "a.wav"};
  f.Tick(0.1);  // publishing does not wait for the next plan
  CHECK(f.host.written.count(kA) == 1);
  const auto r = f.host.written[kA] ? render::Parse(*f.host.written[kA]) : std::nullopt;
  CHECK(r && r->input == render::MakePlan(f.ctx.in).Find(kA)->input && r->audio.hash == H('e') &&
        r->renderer == "alice" && r->length == 12.5 && r->rate == 48000);
  CHECK(f.sync.Rendering().empty());
  // Not rendered again while the render is on its way to the server.
  for (int i = 0; i < 5; ++i) f.Tick();
  CHECK(f.host.renders.size() == 1);
  // The track changes: rendered again after it is quiet.
  if (r) f.ctx.in.renders[kA] = *r;
  f.Tick();
  f.ctx.in.tracks[kA].state = SynthTrack("<ITEM\n>\n");
  f.Tick();
  f.Tick();
  CHECK(f.host.renders.size() == 1);
  f.Tick();
  f.Tick();
  CHECK(f.host.renders.size() == 2);
}

TEST_CASE("render sync: waits for playback, unsent edits and failures") {
  RenderFixture f;
  f.ctx.in = Inputs("alice");
  f.sync.SetTransport(true, false);
  for (int i = 0; i < 5; ++i) f.Tick();
  CHECK(f.host.renders.empty());  // playing
  f.sync.SetTransport(false, false);
  f.ctx.dirty.insert(proto::ObjectRef::Track(kA).Key());
  f.Tick();
  CHECK(f.host.renders.empty());  // local edits not sent yet
  f.ctx.dirty = {"tempo:tempo"};
  f.Tick();
  CHECK(f.host.renders.empty());
  f.ctx.dirty.clear();
  f.Tick();
  CHECK(f.host.renders.size() == 1);
  f.sync.OnRendered(f.host.renders[0].first, std::nullopt, 0, 0, "no render action");
  for (int i = 0; i < 10; ++i) f.Tick();
  CHECK(f.host.renders.size() == 1);  // backs off
  for (int i = 0; i < 25; ++i) f.Tick();
  CHECK(f.host.renders.size() == 2);
  // A file that cannot be read is a failure as well.
  f.sync.OnRendered(f.host.renders[1].first, std::string("/r/bad.wav"), 1, 48000, "");
  f.host.unreadable.insert("/r/bad.wav");
  f.Tick();
  CHECK(f.sync.Rendering().empty() && f.host.written.empty());
}

TEST_CASE("render sync: the side without the plug-in is shown the render; deleted tracks are cleaned up") {
  RenderFixture f;
  f.ctx.in = Inputs("bob");
  f.ctx.in.renders[kA] = SomeRender(render::MakePlan(f.ctx.in).Find(kA)->input);
  f.Tick();
  CHECK(f.host.shown.size() == 1 && f.host.shown[0].guid == kA && f.host.shown[0].status == render::Status::Current);
  CHECK(f.host.renders.empty());
  f.ctx.ready = false;  // disconnected: what plays stays
  f.Tick();
  CHECK(f.host.showCalls == 1);

  RenderFixture g;
  g.ctx.in = Inputs("alice");
  g.ctx.in.renders[kGone] = SomeRender(H('x'));
  g.Tick();
  g.Tick();
  CHECK(g.host.written.count(kGone) && !g.host.written[kGone]);
}
