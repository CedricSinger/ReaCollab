#include "plugin/reaper_project.h"

#include <cstring>
#include <set>

#include "core/chunk.h"
#include "core/fxfiles.h"
#include "core/plugins.h"
#include "plugin/fx_access.h"
#include "core/project_state.h"
#include "core/render.h"
#include "plugin/proxy_tracks.h"
#include "reaper_api.h"

namespace reacollab::plugin {

using proto::ObjectRef;

namespace {

constexpr size_t kInitialChunkBuffer = 1u << 20;
constexpr size_t kMaxChunkBuffer = 512u << 20;

std::string Guid(MediaTrack* tr) {
  char buf[64] = {};
  if (const GUID* g = GetTrackGUID(tr)) guidToString(g, buf);
  return buf;
}

std::vector<MediaTrack*> Tracks() {
  std::vector<MediaTrack*> out;
  const int n = CountTracks(nullptr);
  for (int i = 0; i < n; ++i)
    if (MediaTrack* tr = GetTrack(nullptr, i)) out.push_back(tr);
  return out;
}

MediaTrack* FindTrack(const std::string& guid) {
  for (MediaTrack* tr : Tracks())
    if (Guid(tr) == guid) return tr;
  return nullptr;
}

int IndexOf(MediaTrack* tr) {
  const auto all = Tracks();
  for (size_t i = 0; i < all.size(); ++i)
    if (all[i] == tr) return int(i);
  return -1;
}

void SetGuid(MediaTrack* tr, const std::string& guid) {
  std::string buf = guid;
  buf.push_back('\0');
  GetSetMediaTrackInfo_String(tr, "GUID", buf.data(), true);
}

state::TempoMap ReadTempo() {
  state::TempoMap t;
  double bpm = 120, bpi = 4;
  GetProjectTimeSignature2(nullptr, &bpm, &bpi);
  t.bpm = bpm;
  const int n = CountTempoTimeSigMarkers(nullptr);
  for (int i = 0; i < n; ++i) {
    double time = 0, beat = 0, mbpm = 0;
    int measure = 0, num = 0, denom = 0;
    bool linear = false;
    if (GetTempoTimeSigMarker(nullptr, i, &time, &measure, &beat, &mbpm, &num, &denom, &linear))
      t.markers.push_back({time, mbpm, num, denom, linear});
  }
  return t;
}

void ApplyTempo(const state::TempoMap& t) {
  for (int i = CountTempoTimeSigMarkers(nullptr) - 1; i >= 0; --i) DeleteTempoTimeSigMarker(nullptr, i);
  SetCurrentBPM(nullptr, t.bpm, false);
  for (const auto& m : t.markers)
    SetTempoTimeSigMarker(nullptr, -1, m.time, -1, -1, m.bpm, m.num, m.denom, m.linear);
}

std::vector<state::Marker> ReadMarkers() {
  std::vector<state::Marker> out;
  for (int i = 0;; ++i) {
    bool isrgn = false;
    double pos = 0, end = 0;
    const char* name = nullptr;
    int number = 0, color = 0;
    if (EnumProjectMarkers3(nullptr, i, &isrgn, &pos, &end, &name, &number, &color) == 0) break;
    out.push_back({isrgn, pos, isrgn ? end : 0, number, color, name ? name : ""});
  }
  return out;
}

void ApplyMarkers(const std::vector<state::Marker>& markers) {
  for (int i = CountProjectMarkers(nullptr, nullptr, nullptr) - 1; i >= 0; --i)
    DeleteProjectMarkerByIndex(nullptr, i);
  for (const auto& m : markers) AddProjectMarker2(nullptr, m.region, m.pos, m.end, m.name.c_str(), m.number, m.color);
}

}  // namespace

int ReaperProject::ChangeCount() { return GetProjectStateChangeCount(nullptr); }

void ReaperProject::ReloadTracksUsing(const proto::PluginEntry& plugin) {
  std::vector<std::pair<MediaTrack*, std::string>> todo;
  for (MediaTrack* tr : Tracks()) {
    if (proxy::Is(tr)) continue;
    std::string raw = ReadChunk(tr);
    for (const auto& use : plugins::ParseFx(raw))
      if (plugins::Matches(use, plugin)) {
        todo.emplace_back(tr, std::move(raw));
        break;
      }
  }
  if (todo.empty()) return;
  PreventUIRefresh(1);
  for (const auto& [tr, raw] : todo) SetTrackStateChunk(tr, raw.c_str(), false);
  PreventUIRefresh(-1);
}

std::string ReaperProject::ReadChunk(MediaTrack* tr) {
  if (buf_.size() < kInitialChunkBuffer) buf_.resize(kInitialChunkBuffer);
  for (;;) {
    buf_[0] = 0;
    const bool ok = GetTrackStateChunk(tr, buf_.data(), int(buf_.size()), false);
    const size_t len = strnlen(buf_.data(), buf_.size());
    if (ok && len + 1 < buf_.size()) return std::string(buf_.data(), len);
    if (buf_.size() >= kMaxChunkBuffer) return {};
    buf_.resize(buf_.size() * 4);  // too small (or failed): retry with more room
  }
}

// Folder of the project file, or the recording path of an unsaved project: what relative
// media paths are relative to.
std::string ReaperProject::ProjectDir() {
  char buf[4096] = {};
  EnumProjects(-1, buf, int(sizeof buf));
  std::string p = buf;
  if (const size_t slash = p.find_last_of("/\\"); !p.empty() && slash != std::string::npos) return p.substr(0, slash);
  buf[0] = 0;
  GetProjectPath(buf, int(sizeof buf));
  return buf;
}

std::map<std::string, LocalObject> ReaperProject::ReadAll() {
  std::map<std::string, LocalObject> out;
  const std::string projectDir = ProjectDir();
  bool incomplete = false;
  const chunk::PathToRef pathToRef = [&](const std::string& path) -> std::optional<media::Ref> {
    const bool absolute = (!path.empty() && (path[0] == '/' || path[0] == '\\')) ||
                          (path.size() > 2 && path[1] == ':' && (path[2] == '\\' || path[2] == '/'));
    const std::string full = absolute || projectDir.empty() ? path : projectDir + "/" + path;
    bool pending = false;
    auto ref = media_.RefForPath(full, pending);
    if (pending) incomplete = true;
    return ref;
  };
  const auto tracks = Tracks();
  std::vector<std::string> guids;
  guids.reserve(tracks.size());
  for (MediaTrack* tr : tracks) guids.push_back(Guid(tr));
  const chunk::IndexToGuid indexToGuid = [&](int i) -> std::optional<std::string> {
    if (i < 0 || size_t(i) >= guids.size()) return std::nullopt;
    return guids[size_t(i)];
  };

  // Proxy tracks are local: not shared, not in the track list. A track with a proxy is muted
  // here; its shared mute is the proxy's (§12.5).
  std::map<std::string, MediaTrack*> proxies;
  std::vector<bool> isProxy(tracks.size(), false);
  for (size_t i = 0; i < tracks.size(); ++i)
    if (std::string orig = proxy::Original(tracks[i]); !orig.empty()) {
      isProxy[i] = true;
      proxies.emplace(std::move(orig), tracks[i]);
    }

  std::vector<state::TrackListEntry> list;
  for (size_t i = 0; i < tracks.size(); ++i) {
    if (isProxy[i]) continue;
    const ObjectRef ref = ObjectRef::Track(guids[i]);
    incomplete = false;
    std::string st = chunk::Normalize(ReadChunk(tracks[i]), chunk::Kind::Track, indexToGuid, pathToRef);
    st = AttachFxFiles(tracks[i], std::move(st), incomplete);
    if (auto p = proxies.find(guids[i]); p != proxies.end()) {
      const bool mute = GetMediaTrackInfo_Value(p->second, "B_MUTE") != 0;
      sharedMute_[guids[i]] = mute;
      st = render::WithMute(st, mute);
    } else if (auto m = sharedMute_.find(guids[i]); m != sharedMute_.end()) {
      st = render::WithMute(st, m->second);  // its proxy was deleted; it comes back
    }
    out[ref.Key()] = {ref, std::move(st), incomplete};
    list.push_back({guids[i], int(GetMediaTrackInfo_Value(tracks[i], "I_FOLDERDEPTH"))});
  }
  auto put = [&](const char* type, std::string st) {
    const ObjectRef ref{type, type};
    out[ref.Key()] = {ref, std::move(st)};
  };
  put("tracklist", state::FormatTrackList(list));
  if (MediaTrack* master = GetMasterTrack(nullptr))
    put("master", chunk::Normalize(ReadChunk(master), chunk::Kind::Master, indexToGuid));
  put("tempo", state::FormatTempo(ReadTempo()));
  put("markers", state::FormatMarkers(ReadMarkers()));
  for (const auto& [guid, st] : renders_) {
    const ObjectRef ref = render::Ref(guid);
    out[ref.Key()] = {ref, st};
  }
  return out;
}

// Plugin data files (§12.4): the track's registrations go into its state with the current
// content hash of each file (a file that changed is sent again).
std::string ReaperProject::AttachFxFiles(MediaTrack* tr, std::string state, bool& incomplete) {
  auto entries = fxfiles::Parse(fx::Registrations(tr));
  if (entries.empty()) return state;
  for (auto& e : entries) {
    bool pending = false;
    if (auto r = media_.RefForPath(e.path, pending)) e.hash = r->hash;
    else if (pending) incomplete = true;
    // Missing here: the registration keeps the last known content.
  }
  return fxfiles::Attach(state, fxfiles::Format(entries));
}

// After a track state was applied: point each registered file's FX at the local copy and
// remember the local path. Files still downloading keep the sender's path; the state is
// applied again once they are here.
void ReaperProject::LinkFxFiles(MediaTrack* tr, const ObjectRef& obj, const std::string& state) {
  const auto entries = fxfiles::Parse(fxfiles::Value(state));
  std::vector<fxfiles::Entry> local;
  for (const auto& e : entries) {
    if (!media_.HasLocal(e.hash)) {
      local.push_back(e);
      continue;
    }
    const std::string to = media_.PluginDataPath({e.hash, e.fileName});
    const auto f = fx::Find(tr, e.fx);
    if (!f) {
      warnings_.emplace_back(obj, "Plugin file " + e.fileName + ": the FX it belongs to is not on the track.");
      local.push_back(e);
      continue;
    }
    if (const std::string err = fx::ReplacePath(tr, *f, e.path, to); !err.empty()) {
      warnings_.emplace_back(obj, f->name + " cannot use the shared file " + e.fileName + ": " + err + ".");
      local.push_back(e);
      continue;
    }
    local.push_back({e.fx, e.hash, e.fileName, to});
  }
  fx::SetRegistrations(tr, fxfiles::Format(local));
}

void ReaperProject::SetRender(const std::string& trackGuid, const std::optional<std::string>& state) {
  if (state) renders_[trackGuid] = *state;
  else renders_.erase(trackGuid);
}

std::vector<std::pair<ObjectRef, std::string>> ReaperProject::TakeWarnings() {
  auto out = std::move(warnings_);
  warnings_.clear();
  return out;
}

void ReaperProject::ApplyTrackList(const std::string& st) {
  const auto list = state::ParseTrackList(st);
  if (!list) return;
  for (const auto& e : *list)
    if (!FindTrack(e.guid)) {
      InsertTrackAtIndex(CountTracks(nullptr), false);
      SetGuid(GetTrack(nullptr, CountTracks(nullptr) - 1), e.guid);
    }
  bool inOrder = true;
  for (size_t i = 0; i < list->size() && inOrder; ++i) inOrder = IndexOf(FindTrack((*list)[i].guid)) == int(i);
  // Move each listed track into place (ReorderSelectedTracks moves the selected tracks).
  // Without folders first, so that moving a folder parent cannot take other tracks along.
  if (!inOrder)
    for (MediaTrack* t : Tracks()) SetMediaTrackInfo_Value(t, "I_FOLDERDEPTH", 0);
  for (size_t i = 0; i < list->size() && !inOrder; ++i) {
    MediaTrack* tr = FindTrack((*list)[i].guid);
    if (!tr || IndexOf(tr) == int(i)) continue;
    for (MediaTrack* t : Tracks()) SetTrackSelected(t, t == tr);
    ReorderSelectedTracks(int(i), 0);
  }
  for (const auto& e : *list)
    if (MediaTrack* tr = FindTrack(e.guid)) SetMediaTrackInfo_Value(tr, "I_FOLDERDEPTH", e.folderDepth);
}

void ReaperProject::Apply(const std::vector<Change>& changes) {
  std::set<std::string> selected;
  for (MediaTrack* tr : Tracks())
    if (IsTrackSelected(tr)) selected.insert(Guid(tr));

  for (const auto& c : changes)
    if (render::IsRender(c.object)) SetRender(c.object.id, c.state);

  PreventUIRefresh(1);
  for (const auto& c : changes)
    if (c.object.type == "tracklist" && c.state) ApplyTrackList(*c.state);
  for (const auto& c : changes)
    if (c.object.type == "track" && !c.state)
      if (MediaTrack* tr = FindTrack(c.object.id)) DeleteTrack(tr);

  auto proxies = proxy::All();
  for (const auto& c : changes) {
    if (c.object.type != "track" || !c.state) continue;
    MediaTrack* tr = FindTrack(c.object.id);
    if (!tr) {  // not in any tracklist yet: add it at the end
      InsertTrackAtIndex(CountTracks(nullptr), false);
      tr = GetTrack(nullptr, CountTracks(nullptr) - 1);
      SetGuid(tr, c.object.id);
    }
    const auto tracks = Tracks();
    std::vector<std::string> guids;
    for (MediaTrack* t : tracks) guids.push_back(Guid(t));
    const chunk::GuidToIndex guidToIndex = [&](const std::string& g) -> std::optional<int> {
      for (size_t i = 0; i < guids.size(); ++i)
        if (guids[i] == g) return int(i);
      return std::nullopt;
    };
    const std::string raw = chunk::Denormalize(*c.state, chunk::Kind::Track, ReadChunk(tr), guidToIndex,
                                               [&](const media::Ref& r) { return media_.LocalPath(r); });
    SetTrackStateChunk(tr, raw.c_str(), false);
    LinkFxFiles(tr, c.object, *c.state);
    // Played by its proxy here: the shared mute goes to the proxy, the track stays muted.
    const auto p = proxies.find(c.object.id);
    if (p != proxies.end() || sharedMute_.count(c.object.id)) {
      const bool mute = render::Muted(*c.state).value_or(false);
      sharedMute_[c.object.id] = mute;
      if (p != proxies.end()) SetMediaTrackInfo_Value(p->second, "B_MUTE", mute ? 1 : 0);
      SetMediaTrackInfo_Value(tr, "B_MUTE", 1);
    }
  }

  for (const auto& c : changes) {
    if (!c.state) continue;
    if (c.object.type == "master") {
      if (MediaTrack* master = GetMasterTrack(nullptr)) {
        const std::string raw = chunk::Denormalize(*c.state, chunk::Kind::Master, ReadChunk(master), {});
        SetTrackStateChunk(master, raw.c_str(), false);
      }
    } else if (c.object.type == "tempo") {
      if (auto t = state::ParseTempo(*c.state)) ApplyTempo(*t);
    } else if (c.object.type == "markers") {
      if (auto m = state::ParseMarkers(*c.state)) ApplyMarkers(*m);
    }
  }

  for (MediaTrack* tr : Tracks()) {
    const bool want = selected.count(Guid(tr)) > 0;
    if (IsTrackSelected(tr) != want) SetTrackSelected(tr, want);
  }
  PreventUIRefresh(-1);
  TrackList_AdjustWindows(false);
  UpdateArrange();
  UpdateTimeline();
}

// REAPER's description of the latest undo point. It may be older than the change being sent
// (not every change makes an undo point); good enough as a label for the history.
std::string ReaperProject::UndoLabel() {
  const char* s = Undo_CanUndo2(nullptr);
  return s ? s : "";
}

std::string ReaperProject::DisplayName(const ObjectRef& o) {
  if (o.type == "track") {
    if (MediaTrack* tr = FindTrack(o.id)) {
      char name[256] = {};
      GetTrackName(tr, name, sizeof name);
      return "track " + std::to_string(IndexOf(tr) + 1) + " \"" + name + "\"";
    }
    return "a track";
  }
  if (o.type == "master") return "the master track";
  if (o.type == "tracklist") return "the track list";
  if (o.type == "tempo") return "the tempo map";
  if (o.type == "markers") return "the markers";
  if (render::IsRender(o)) return "the rendered audio of " + DisplayName(ObjectRef::Track(o.id));
  return o.Key();
}

}  // namespace reacollab::plugin
