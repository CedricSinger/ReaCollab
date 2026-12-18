#include "plugin/proxy_tracks.h"

#include <cstring>
#include <vector>

#include "reaper_api.h"

namespace reacollab::plugin::proxy {

std::string Ext(MediaTrack* tr, const char* key) {
  if (!tr) return {};
  char buf[512] = {};
  if (!GetSetMediaTrackInfo_String(tr, key, buf, false)) return {};
  return std::string(buf, strnlen(buf, sizeof buf));
}

void SetExt(MediaTrack* tr, const char* key, const std::string& value) {
  if (!tr) return;
  std::string v = value;
  v.push_back('\0');
  GetSetMediaTrackInfo_String(tr, key, v.data(), true);
}

std::string Original(MediaTrack* tr) { return Ext(tr, kOriginalKey); }

std::map<std::string, MediaTrack*> All() {
  std::map<std::string, MediaTrack*> out;
  const int n = CountTracks(nullptr);
  for (int i = 0; i < n; ++i)
    if (MediaTrack* tr = GetTrack(nullptr, i))
      if (std::string g = Original(tr); !g.empty()) out.emplace(std::move(g), tr);
  return out;
}

}  // namespace reacollab::plugin::proxy
