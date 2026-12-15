#pragma once

#include "reaper_api.h"

namespace reacollab::plugin {

class App;

// Hidden control surface: REAPER notifies it about selection, track list and
// transport changes, which it forwards to the App (main thread).
class ControlSurface final : public IReaperControlSurface {
 public:
  explicit ControlSurface(App& app) : app_(app) {}

  const char* GetTypeString() override { return "REACOLLAB"; }
  const char* GetDescString() override { return "ReaCollab"; }
  const char* GetConfigString() override { return ""; }

  void SetTrackListChange() override;
  void SetSurfaceSelected(MediaTrack* track, bool selected) override;
  void OnTrackSelection(MediaTrack* track) override;
  void SetPlayState(bool play, bool pause, bool rec) override;

 private:
  App& app_;
};

}  // namespace reacollab::plugin
