#pragma once

// Read-only queries of the current REAPER project. Main thread only.

#include <string>
#include <vector>

namespace reacollab::plugin {

struct TrackInfo {
  int index = 0;  // 1-based, as shown in REAPER
  std::string guid;
  std::string name;
};

std::vector<TrackInfo> ListTracks();
std::vector<std::string> SelectedTrackGuids();

// "stopped" | "playing" | "paused" | "recording"
std::string PlayState();
double EditCursor();

}  // namespace reacollab::plugin
