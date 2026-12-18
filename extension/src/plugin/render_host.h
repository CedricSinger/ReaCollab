#pragma once

// RenderHost for REAPER (ARCHITECTURE.md §12.5): renders a track as a pre-fader stem with
// REAPER's own renderer and plays renders of other machines on local proxy tracks.
// Main thread only.

#include <functional>
#include <string>
#include <vector>

#include "core/render_sync.h"
#include "net/media_library.h"
#include "plugin/reaper_project.h"

namespace reacollab::plugin {

class ReaperRenderHost : public RenderHost {
 public:
  using Tell = std::function<void(const std::string&)>;
  ReaperRenderHost(ReaperProject& project, net::MediaLibrary& media, Tell tell)
      : project_(project), media_(media), tell_(std::move(tell)) {}
  void SetSync(RenderSync* sync) { sync_ = sync; }

  void RenderTrack(const std::string& job, const std::string& trackGuid) override;
  std::optional<media::Ref> FileRef(const std::string& path, bool& pending) override;
  void SetRender(const std::string& trackGuid, const std::optional<std::string>& state) override;
  void ShowRenders(const std::vector<render::TrackPlan>& missingHere) override;

  // Removes every proxy track and unmutes the real tracks as their proxies were (leaving the
  // session).
  void RemoveProxies();

 private:
  std::string Render(const std::string& job, const std::string& trackGuid, double& length);
  void Unproxy(const std::string& originalGuid, MediaTrack* proxy);

  ReaperProject& project_;
  net::MediaLibrary& media_;
  Tell tell_;
  RenderSync* sync_ = nullptr;
};

}  // namespace reacollab::plugin
