#pragma once

// Remote rendering on one machine (ARCHITECTURE.md §12.5): plans every second who renders
// what (render::MakePlan), renders the tracks this machine is the renderer of when nothing
// else is going on, publishes the results as `render` objects and tells the host which
// rendered audio to play.

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/render.h"

namespace reacollab {

class SessionClient;
class SyncEngine;
class PluginSync;

// What the planner reads. EngineRenderContext reads it from the running session.
class RenderContext {
 public:
  virtual ~RenderContext() = default;
  // In a session and caught up; my manifest is known.
  virtual bool Ready() const = 0;
  virtual render::PlanInput Inputs() const = 0;
  // The local copy of the object is what was last applied or sent, and nothing is on its
  // way for it in either direction.
  virtual bool Clean(const proto::ObjectRef& o) const = 0;
};

class EngineRenderContext : public RenderContext {
 public:
  EngineRenderContext(const SessionClient& client, const SyncEngine& engine, const PluginSync& plugins)
      : client_(client), engine_(engine), plugins_(plugins) {}
  bool Ready() const override;
  render::PlanInput Inputs() const override;
  bool Clean(const proto::ObjectRef& o) const override;

 private:
  const SessionClient& client_;
  const SyncEngine& engine_;
  const PluginSync& plugins_;
};

class RenderHost {
 public:
  virtual ~RenderHost() = default;
  // Renders the track's output (its FX, what is sent into it, post-fader) from the project
  // start to its end into a file. -> RenderSync::OnRendered
  virtual void RenderTrack(const std::string& job, const std::string& trackGuid) = 0;
  // The content reference of a local file; pending while it is being hashed.
  virtual std::optional<media::Ref> FileRef(const std::string& path, bool& pending) = 0;
  // Writes the track's render object into the local project (nullopt: removes it); the
  // sync engine sends it like any other change.
  virtual void SetRender(const std::string& trackGuid, const std::optional<std::string>& state) = 0;
  // The tracks this machine cannot play itself and their renders (called every plan).
  virtual void ShowRenders(const std::vector<render::TrackPlan>& missingHere) = 0;
};

class RenderSync {
 public:
  using Clock = std::function<double()>;
  struct Timing {
    double interval = 1;   // plan this often
    double quiet = 3;      // render once the input has not changed for this long
    double retry = 30;     // after a failed render
  };

  RenderSync(RenderContext& ctx, RenderHost& host, Clock clock);
  RenderSync(RenderContext& ctx, RenderHost& host, Clock clock, Timing t);

  void SetTransport(bool playing, bool recording) { busy_ = playing || recording; }
  void SetUserId(const std::string& me) { me_ = me; }
  void Tick();

  const render::Plan& LastPlan() const { return plan_; }
  // The track being rendered or hashed right now ("" when none).
  const std::string& Rendering() const { return job_ ? job_->guid : empty_; }

  void OnRendered(const std::string& job, std::optional<std::string> path, double length, int rate,
                  const std::string& error);

 private:
  struct Job {
    std::string id;
    std::string guid;
    std::string input;
    bool rendered = false;
    std::string path;
    double length = 0;
    int rate = 0;
  };
  void StartNext(double now, const render::PlanInput& in);

  RenderContext& ctx_;
  RenderHost& host_;
  Clock clock_;
  Timing timing_;
  std::string me_;
  bool busy_ = false;
  double lastPlan_ = -1e9;
  render::Plan plan_;
  std::optional<Job> job_;
  int jobCounter_ = 0;
  std::map<std::string, std::pair<std::string, double>> inputSince_;  // guid -> (input, first seen)
  std::map<std::string, double> failedUntil_;                          // guid -> time
  std::map<std::string, std::string> published_;                       // guid -> input we sent
  std::set<std::string> deleted_;
  std::string empty_;
};

}  // namespace reacollab
