#include "core/render_sync.h"

#include "core/plugin_sync.h"
#include "core/session_client.h"
#include "core/sync_engine.h"

namespace reacollab {

// ---------------------------------------------------------------------------
// EngineRenderContext
// ---------------------------------------------------------------------------

bool EngineRenderContext::Ready() const {
  return client_.State() == ConnState::Connected && engine_.GetPhase() == SyncEngine::Phase::Ready &&
         plugins_.HasManifest() && !client_.UserId().empty();
}

render::PlanInput EngineRenderContext::Inputs() const {
  render::PlanInput in;
  in.me = client_.UserId();
  in.online.insert(in.me);
  for (const auto& u : client_.Users())
    if (u.online) in.online.insert(u.id);
  in.manifests = client_.Manifests();
  if (plugins_.HasManifest()) in.manifests[in.me] = plugins_.LocalManifest();
  for (const auto& o : engine_.ServerObjects()) {
    if (o.ref.type == "track") {
      in.tracks[o.ref.id] = {o.state, o.hash, engine_.History().LastAuthor(o.ref).value_or("")};
    } else if (o.ref.type == "tempo") {
      in.tempoHash = o.hash;
    } else if (render::IsRender(o.ref)) {
      if (auto r = render::Parse(o.state)) in.renders[o.ref.id] = *r;
    }
  }
  return in;
}

bool EngineRenderContext::Clean(const proto::ObjectRef& o) const { return engine_.Clean(o); }

// ---------------------------------------------------------------------------
// RenderSync
// ---------------------------------------------------------------------------

RenderSync::RenderSync(RenderContext& ctx, RenderHost& host, Clock clock)
    : RenderSync(ctx, host, std::move(clock), Timing{}) {}

RenderSync::RenderSync(RenderContext& ctx, RenderHost& host, Clock clock, Timing t)
    : ctx_(ctx), host_(host), clock_(std::move(clock)), timing_(t) {}

void RenderSync::Tick() {
  const double now = clock_();

  // A finished render is published once its file is hashed (so the media pipeline knows it).
  if (job_ && job_->rendered) {
    bool pending = false;
    if (auto ref = host_.FileRef(job_->path, pending)) {
      host_.SetRender(job_->guid, render::Format({job_->input, *ref, job_->length, job_->rate, me_}));
      published_[job_->guid] = job_->input;
      job_.reset();
    } else if (!pending) {
      failedUntil_[job_->guid] = now + timing_.retry;
      job_.reset();
    }
  }

  if (now - lastPlan_ < timing_.interval) return;
  lastPlan_ = now;
  if (!ctx_.Ready()) return;  // keep what plays; nothing to decide offline

  const render::PlanInput in = ctx_.Inputs();
  me_ = in.me;
  plan_ = render::MakePlan(in);

  std::vector<render::TrackPlan> missingHere;
  for (const auto& t : plan_.tracks)
    if (t.MissingHere()) missingHere.push_back(t);
  host_.ShowRenders(missingHere);

  for (const auto& guid : plan_.toDelete)
    if (deleted_.insert(guid).second) host_.SetRender(guid, std::nullopt);

  for (const auto& t : plan_.tracks) {
    auto& since = inputSince_[t.guid];
    if (since.first != t.input) since = {t.input, now};
    // What we published has arrived on the server.
    if (auto p = published_.find(t.guid); p != published_.end() && t.render && t.render->input == p->second)
      published_.erase(p);
  }
  if (!job_ && !busy_) StartNext(now, in);
}

void RenderSync::StartNext(double now, const render::PlanInput& in) {
  for (const auto& guid : plan_.toRender) {
    const render::TrackPlan* tp = plan_.Find(guid);
    if (!tp) continue;
    if (auto p = published_.find(guid); p != published_.end() && p->second == tp->input) continue;  // on its way
    if (auto f = failedUntil_.find(guid); f != failedUntil_.end() && now < f->second) continue;
    if (now - inputSince_[guid].second < timing_.quiet) continue;  // still being edited
    // Render what everyone has: the track, the tempo map and the senders as on the server.
    bool clean = ctx_.Clean(proto::ObjectRef::Track(guid)) && ctx_.Clean({"tempo", "tempo"});
    if (auto t = in.tracks.find(guid); clean && t != in.tracks.end())
      for (const auto& s : render::Senders(t->second.state))
        if (in.tracks.count(s) && !ctx_.Clean(proto::ObjectRef::Track(s))) clean = false;
    if (!clean) continue;
    Job j;
    j.id = "render-" + std::to_string(++jobCounter_);
    j.guid = guid;
    j.input = tp->input;
    job_ = std::move(j);
    host_.RenderTrack(job_->id, guid);  // may answer right away
    return;
  }
}

void RenderSync::OnRendered(const std::string& job, std::optional<std::string> path, double length, int rate,
                            const std::string& /*error: the host reports it*/) {
  if (!job_ || job_->id != job || job_->rendered) return;
  if (!path || length <= 0) {
    failedUntil_[job_->guid] = clock_() + timing_.retry;
    job_.reset();
    return;
  }
  job_->rendered = true;
  job_->path = *path;
  job_->length = length;
  job_->rate = rate;
}

}  // namespace reacollab
