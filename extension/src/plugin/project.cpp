#include "plugin/project.h"

#include "plugin/proxy_tracks.h"
#include "reaper_api.h"

namespace reacollab::plugin {

namespace {

std::string Guid(MediaTrack* tr) {
  char buf[64] = {};
  if (const GUID* g = GetTrackGUID(tr)) guidToString(g, buf);
  return buf;
}

}  // namespace

std::vector<TrackInfo> ListTracks() {
  std::vector<TrackInfo> out;
  const int n = CountTracks(nullptr);
  out.reserve(n > 0 ? n : 0);
  for (int i = 0; i < n; ++i) {
    MediaTrack* tr = GetTrack(nullptr, i);
    if (!tr || proxy::Is(tr)) continue;
    char name[512] = {};
    GetTrackName(tr, name, sizeof(name));
    out.push_back({i + 1, Guid(tr), name});
  }
  return out;
}

std::vector<std::string> SelectedTrackGuids() {
  std::vector<std::string> out;
  const int n = CountSelectedTracks(nullptr);
  for (int i = 0; i < n; ++i)
    if (MediaTrack* tr = GetSelectedTrack(nullptr, i); tr && !proxy::Is(tr)) out.push_back(Guid(tr));
  return out;
}

std::string PlayState() {
  const int s = GetPlayState();  // &1 playing, &2 paused, &4 recording
  if (s & 4) return "recording";
  if (s & 2) return "paused";
  if (s & 1) return "playing";
  return "stopped";
}

double EditCursor() { return GetCursorPosition(); }

}  // namespace reacollab::plugin
