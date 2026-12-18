#include "plugin/render_host.h"

#include <cstring>
#include <ctime>
#include <filesystem>
#include <stdexcept>
#include <map>
#include <system_error>

#include "net/fs_util.h"
#include "plugin/fx_access.h"
#include "plugin/proxy_tracks.h"
#include "reaper_api.h"

namespace reacollab::plugin {

namespace {

// "File: Render project, using the most recent render settings, auto-close render dialog".
constexpr int kRenderAction = 42230;
constexpr double kTail = 2.0;  // seconds after the project end (reverb, release)
constexpr int kRate = 48000;
// Stems of the selected tracks (&3), pre-fader (&8192), delay the start so that FX can load
// samples (&(16 << 16), RENDER_DELAY seconds).
constexpr int kRenderSettings = 3 | 8192 | (16 << 16);

const char* const kNumbers[] = {"RENDER_SETTINGS", "RENDER_BOUNDSFLAG", "RENDER_STARTPOS", "RENDER_ENDPOS",
                                "RENDER_SRATE",    "RENDER_CHANNELS",   "RENDER_ADDTOPROJ", "RENDER_NORMALIZE",
                                "RENDER_TAILFLAG", "RENDER_DELAY"};
const char* const kStrings[] = {"RENDER_FILE", "RENDER_PATTERN", "RENDER_FORMAT", "RENDER_FORMAT2"};

std::string GetString(const char* key) {
  std::vector<char> buf(1u << 16);
  if (!GetSetProjectInfo_String(nullptr, key, buf.data(), false)) return {};
  return std::string(buf.data(), strnlen(buf.data(), buf.size()));
}

void SetString(const char* key, const std::string& value) {
  std::string v = value;
  v.push_back('\0');
  GetSetProjectInfo_String(nullptr, key, v.data(), true);
}

// The project's render settings and the track selection, put back when it goes out of scope.
class SavedRenderSettings {
 public:
  SavedRenderSettings() {
    for (const char* k : kNumbers) numbers_[k] = GetSetProjectInfo(nullptr, k, 0, false);
    for (const char* k : kStrings) strings_[k] = GetString(k);
    const int n = CountTracks(nullptr);
    for (int i = 0; i < n; ++i)
      if (MediaTrack* tr = GetTrack(nullptr, i)) selection_.emplace_back(tr, IsTrackSelected(tr));
  }
  ~SavedRenderSettings() {
    for (const auto& [k, v] : numbers_) GetSetProjectInfo(nullptr, k.c_str(), v, true);
    for (const auto& [k, v] : strings_) SetString(k.c_str(), v);
    for (const auto& [tr, sel] : selection_)
      if (IsTrackSelected(tr) != sel) SetTrackSelected(tr, sel);
  }
  SavedRenderSettings(const SavedRenderSettings&) = delete;
  SavedRenderSettings& operator=(const SavedRenderSettings&) = delete;

 private:
  std::map<std::string, double> numbers_;
  std::map<std::string, std::string> strings_;
  std::vector<std::pair<MediaTrack*, bool>> selection_;
};

std::string TrackLabel(MediaTrack* tr) {
  char name[256] = {};
  GetTrackName(tr, name, sizeof name);
  return std::string("\"") + name + "\"";
}

bool Differs(double a, double b) { return a < b - 1e-9 || a > b + 1e-9; }

void SetIfDifferent(MediaTrack* tr, const char* key, double v) {
  if (Differs(GetMediaTrackInfo_Value(tr, key), v)) SetMediaTrackInfo_Value(tr, key, v);
}

}  // namespace

void ReaperRenderHost::RenderTrack(const std::string& job, const std::string& trackGuid) {
  double length = 0;
  std::string error;
  std::string path;
  try {
    path = Render(job, trackGuid, length);
  } catch (const std::exception& e) {
    error = e.what();
  }
  if (!error.empty()) tell_("Rendering a track for the others failed: " + error + ".");
  if (sync_)
    sync_->OnRendered(job, error.empty() ? std::optional<std::string>(path) : std::nullopt, length, kRate, error);
}

// Renders synchronously (REAPER shows its render progress window meanwhile). Throws a
// sentence for the user.
std::string ReaperRenderHost::Render(const std::string& job, const std::string& trackGuid, double& length) {
  MediaTrack* tr = fx::TrackByGuid(trackGuid);
  if (!tr) throw std::runtime_error("the track is gone");
  const double end = GetProjectLength(nullptr);
  if (end <= 0) throw std::runtime_error("the project is empty");
  if (media_.Root().empty()) throw std::runtime_error("no media folder");
  const auto dir = net::P(media_.Root()) / "renders";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) throw std::runtime_error("cannot create " + net::U8(dir));

  std::string name = trackGuid;
  std::erase_if(name, [](char c) { return c == '{' || c == '}'; });
  name += "-" + std::to_string(std::time(nullptr)) + "-" + job;

  std::string target;
  {
    SavedRenderSettings saved;
    PreventUIRefresh(1);
    const int n = CountTracks(nullptr);
    for (int i = 0; i < n; ++i)
      if (MediaTrack* t = GetTrack(nullptr, i)) SetTrackSelected(t, t == tr);
    PreventUIRefresh(-1);
    GetSetProjectInfo(nullptr, "RENDER_SETTINGS", kRenderSettings, true);
    GetSetProjectInfo(nullptr, "RENDER_BOUNDSFLAG", 0, true);
    GetSetProjectInfo(nullptr, "RENDER_STARTPOS", 0, true);
    GetSetProjectInfo(nullptr, "RENDER_ENDPOS", end + kTail, true);
    GetSetProjectInfo(nullptr, "RENDER_SRATE", kRate, true);
    GetSetProjectInfo(nullptr, "RENDER_CHANNELS", 2, true);
    GetSetProjectInfo(nullptr, "RENDER_ADDTOPROJ", 0, true);
    GetSetProjectInfo(nullptr, "RENDER_NORMALIZE", 0, true);
    GetSetProjectInfo(nullptr, "RENDER_TAILFLAG", 0, true);
    GetSetProjectInfo(nullptr, "RENDER_DELAY", 1, true);
    SetString("RENDER_FILE", net::U8(dir));
    SetString("RENDER_PATTERN", name);
    SetString("RENDER_FORMAT", "evaw");  // WAV with REAPER's default settings
    SetString("RENDER_FORMAT2", "");     // no secondary format
    target = GetString("RENDER_TARGETS");
    if (const size_t semi = target.find(';'); semi != std::string::npos) target.resize(semi);
    if (target.empty()) throw std::runtime_error("REAPER names no file to render to");
    Main_OnCommand(kRenderAction, 0);
  }
  const auto file = net::P(target);
  if (!std::filesystem::is_regular_file(file, ec) || std::filesystem::file_size(file, ec) == 0)
    throw std::runtime_error("REAPER did not write " + target + " (track " + TrackLabel(tr) + ")");
  length = end + kTail;
  return target;
}

std::optional<media::Ref> ReaperRenderHost::FileRef(const std::string& path, bool& pending) {
  return media_.RefForPath(path, pending);
}

void ReaperRenderHost::SetRender(const std::string& trackGuid, const std::optional<std::string>& state) {
  project_.SetRender(trackGuid, state);
}

// Gives the real track its shared mute back and deletes its proxy (if it still exists).
void ReaperRenderHost::Unproxy(const std::string& originalGuid, MediaTrack* p) {
  const auto& shared = project_.SharedMutes();
  const auto m = shared.find(originalGuid);
  const bool mute = p ? GetMediaTrackInfo_Value(p, "B_MUTE") != 0 : m != shared.end() && m->second;
  if (MediaTrack* tr = fx::TrackByGuid(originalGuid)) SetMediaTrackInfo_Value(tr, "B_MUTE", mute ? 1 : 0);
  if (p) DeleteTrack(p);
  project_.ReleaseMute(originalGuid);
}

void ReaperRenderHost::ShowRenders(const std::vector<render::TrackPlan>& missingHere) {
  std::map<std::string, const render::Render*> want;
  for (const auto& tp : missingHere)
    if (tp.render) want[tp.guid] = &*tp.render;

  auto proxies = proxy::All();
  bool changed = false;
  PreventUIRefresh(1);
  for (auto it = proxies.begin(); it != proxies.end();) {
    if (want.count(it->first) && fx::TrackByGuid(it->first)) {
      ++it;
      continue;
    }
    Unproxy(it->first, it->second);
    it = proxies.erase(it);
    changed = true;
  }
  // Tracks whose proxy was deleted by hand and that need none any more.
  std::vector<std::string> stale;
  for (const auto& [guid, mute] : project_.SharedMutes())
    if (!proxies.count(guid) && (!want.count(guid) || !fx::TrackByGuid(guid))) stale.push_back(guid);
  for (const auto& guid : stale) {
    Unproxy(guid, nullptr);
    changed = true;
  }

  for (const auto& [guid, r] : want) {
    MediaTrack* tr = fx::TrackByGuid(guid);
    if (!tr) continue;
    const bool local = media_.HasLocal(r->audio.hash);
    auto it = proxies.find(guid);
    MediaTrack* p = it == proxies.end() ? nullptr : it->second;
    if (!p) {
      if (!local) continue;  // nothing to play yet
      InsertTrackAtIndex(CountTracks(nullptr), false);
      p = GetTrack(nullptr, CountTracks(nullptr) - 1);
      if (!p) continue;
      proxy::SetExt(p, proxy::kOriginalKey, guid);
      // A proxy deleted by hand comes back with the remembered shared mute.
      const auto& shared = project_.SharedMutes();
      const auto m = shared.find(guid);
      const bool mute = m != shared.end() ? m->second : GetMediaTrackInfo_Value(tr, "B_MUTE") != 0;
      SetMediaTrackInfo_Value(p, "B_MUTE", mute ? 1 : 0);
      project_.SetSharedMute(guid, mute);
      SetMediaTrackInfo_Value(tr, "B_MUTE", 1);
      changed = true;
    }
    // Unmuting the real track (muted here while it has a proxy) unmutes the track for everyone.
    if (GetMediaTrackInfo_Value(tr, "B_MUTE") == 0) {
      SetIfDifferent(p, "B_MUTE", 0);
      project_.SetSharedMute(guid, false);
      SetMediaTrackInfo_Value(tr, "B_MUTE", 1);
    }
    // The render is pre-fader: the proxy follows the real track's fader and solo.
    SetIfDifferent(p, "D_VOL", GetMediaTrackInfo_Value(tr, "D_VOL"));
    SetIfDifferent(p, "D_PAN", GetMediaTrackInfo_Value(tr, "D_PAN"));
    SetIfDifferent(p, "I_SOLO", GetMediaTrackInfo_Value(tr, "I_SOLO"));
    char name[256] = {};
    GetTrackName(tr, name, sizeof name);
    std::string wantName = std::string(name) + " [rendered]";
    char cur[300] = {};
    GetSetMediaTrackInfo_String(p, "P_NAME", cur, false);
    if (wantName != cur) {
      wantName.push_back('\0');
      GetSetMediaTrackInfo_String(p, "P_NAME", wantName.data(), true);
    }

    if (!local || proxy::Ext(p, proxy::kAudioKey) == r->audio.hash) continue;
    for (int i = CountTrackMediaItems(p) - 1; i >= 0; --i)
      if (MediaItem* item = GetTrackMediaItem(p, i)) DeleteTrackMediaItem(p, item);
    MediaItem* item = AddMediaItemToTrack(p);
    MediaItem_Take* take = item ? AddTakeToMediaItem(item) : nullptr;
    PCM_source* src = PCM_Source_CreateFromFile(media_.LocalPath(r->audio).c_str());
    if (item && take && src) {
      SetMediaItemTake_Source(take, src);
      SetMediaItemInfo_Value(item, "D_POSITION", 0);
      SetMediaItemInfo_Value(item, "D_LENGTH", r->length);
      SetMediaItemInfo_Value(item, "C_LOCK", 1);
      proxy::SetExt(p, proxy::kAudioKey, r->audio.hash);
    } else if (src) {
      PCM_Source_Destroy(src);
    }
    changed = true;
  }
  PreventUIRefresh(-1);
  if (changed) {
    TrackList_AdjustWindows(false);
    UpdateArrange();
  }
}

void ReaperRenderHost::RemoveProxies() {
  const auto proxies = proxy::All();
  std::vector<std::string> rest;
  for (const auto& [guid, mute] : project_.SharedMutes())
    if (!proxies.count(guid)) rest.push_back(guid);
  if (proxies.empty() && rest.empty()) return;
  PreventUIRefresh(1);
  for (const auto& [guid, p] : proxies) Unproxy(guid, p);
  for (const auto& guid : rest) Unproxy(guid, nullptr);
  PreventUIRefresh(-1);
  TrackList_AdjustWindows(false);
  UpdateArrange();
}

}  // namespace reacollab::plugin
