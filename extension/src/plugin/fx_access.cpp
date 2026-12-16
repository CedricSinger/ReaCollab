#include "plugin/fx_access.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>

#include "core/base64.h"
#include "core/fxfiles.h"
#include "reaper_api.h"

namespace reacollab::plugin::fx {

namespace {

constexpr int kInputFx = 0x1000000;
constexpr size_t kMaxChunk = 256u << 20;
constexpr int kMaxRs5kFiles = 128;

std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// A named config value of any size ("" when the FX does not have it).
std::optional<std::string> GetParm(MediaTrack* tr, int idx, const char* name) {
  std::vector<char> buf(4096);
  for (;;) {
    buf[0] = 0;
    if (!TrackFX_GetNamedConfigParm(tr, idx, name, buf.data(), int(buf.size()))) return std::nullopt;
    const size_t len = strnlen(buf.data(), buf.size());
    if (len + 1 < buf.size()) return std::string(buf.data(), len);
    if (buf.size() >= kMaxChunk) return std::nullopt;
    buf.resize(buf.size() * 8);  // filled up: may be cut off
  }
}

std::string Guid(MediaTrack* tr, int idx) {
  char buf[64] = {};
  if (const GUID* g = TrackFX_GetFXGUID(tr, idx)) guidToString(g, buf);
  return buf;
}

Info Describe(MediaTrack* tr, int idx) {
  Info i;
  i.index = idx;
  i.guid = Guid(tr, idx);
  char name[512] = {};
  TrackFX_GetFXName(tr, idx, name, int(sizeof name));
  i.name = name;
  i.type = GetParm(tr, idx, "fx_type").value_or("");
  const std::string ident = Lower(GetParm(tr, idx, "fx_ident").value_or(""));
  i.rs5k = ident.find("reasamplomatic") != std::string::npos;
  return i;
}

const char* ChunkParm(const Info& fx) {
  const std::string t = Lower(fx.type);
  if (t.rfind("clap", 0) == 0) return "clap_chunk";
  if (t.rfind("vst", 0) == 0) return "vst_chunk";  // VST, VSTi, VST3, VST3i
  return nullptr;
}

std::vector<std::string> Rs5kFiles(MediaTrack* tr, const Info& fx) {
  std::vector<std::string> out;
  for (int i = 0; i < kMaxRs5kFiles; ++i) {
    const auto f = GetParm(tr, fx.index, ("FILE" + std::to_string(i)).c_str());
    if (!f || f->empty()) break;
    out.push_back(*f);
  }
  return out;
}

bool Exists(const std::string& path) {
  std::error_code ec;
#ifdef _WIN32
  const std::filesystem::path p(std::u8string(path.begin(), path.end()));
#else
  const std::filesystem::path p(path);
#endif
  return std::filesystem::is_regular_file(p, ec);
}

}  // namespace

std::string TrackGuid(MediaTrack* tr) {
  char buf[64] = {};
  if (const GUID* g = tr ? GetTrackGUID(tr) : nullptr) guidToString(g, buf);
  return buf;
}

MediaTrack* TrackByGuid(const std::string& guid) {
  const int n = CountTracks(nullptr);
  for (int i = 0; i < n; ++i)
    if (MediaTrack* tr = GetTrack(nullptr, i); tr && TrackGuid(tr) == guid) return tr;
  return nullptr;
}

std::vector<Info> List(MediaTrack* tr) {
  std::vector<Info> out;
  if (!tr) return out;
  const int n = TrackFX_GetCount(tr);
  for (int i = 0; i < n; ++i) out.push_back(Describe(tr, i));
  const int rec = TrackFX_GetRecCount(tr);
  for (int i = 0; i < rec; ++i) out.push_back(Describe(tr, kInputFx + i));
  return out;
}

std::optional<Info> Find(MediaTrack* tr, const std::string& guid) {
  if (!tr || guid.empty()) return std::nullopt;
  const int n = TrackFX_GetCount(tr);
  for (int i = 0; i < n; ++i)
    if (Guid(tr, i) == guid) return Describe(tr, i);
  const int rec = TrackFX_GetRecCount(tr);
  for (int i = 0; i < rec; ++i)
    if (Guid(tr, kInputFx + i) == guid) return Describe(tr, kInputFx + i);
  return std::nullopt;
}

bool Readable(const Info& fx) { return fx.rs5k || ChunkParm(fx) != nullptr; }

std::vector<std::string> Paths(MediaTrack* tr, const Info& fx) {
  if (fx.rs5k) {
    std::vector<std::string> out;
    for (const auto& f : Rs5kFiles(tr, fx))
      if (Exists(f)) out.push_back(f);
    return out;
  }
  const char* parm = ChunkParm(fx);
  if (!parm) return {};
  const auto text = GetParm(tr, fx.index, parm);
  const auto data = text ? base64::Decode(*text) : std::nullopt;
  if (!data) return {};
  return fxfiles::FindPaths(*data, Exists);
}

std::string ReplacePath(MediaTrack* tr, const Info& fx, const std::string& from, const std::string& to) {
  if (from == to) return {};
  if (fx.rs5k) {
    const auto files = Rs5kFiles(tr, fx);
    bool any = false;
    for (size_t i = 0; i < files.size(); ++i)
      if (files[i] == from) {
        TrackFX_SetNamedConfigParm(tr, fx.index, ("FILE" + std::to_string(i)).c_str(), to.c_str());
        any = true;
      }
    if (!any) return "its file list does not contain " + from;
    TrackFX_SetNamedConfigParm(tr, fx.index, "DONE", "");
    const auto after = Rs5kFiles(tr, fx);
    if (std::find(after.begin(), after.end(), to) == after.end()) return "it did not take the new path " + to;
    return {};
  }
  const char* parm = ChunkParm(fx);
  if (!parm) return "the path cannot be changed in " + fx.type + " plug-ins";
  const auto text = GetParm(tr, fx.index, parm);
  const auto data = text ? base64::Decode(*text) : std::nullopt;
  if (!data) return "its state cannot be read";
  const auto r = fxfiles::RewritePath(*data, from, to);
  switch (r.status) {
    case fxfiles::RewriteStatus::NotFound:
      // Already pointing here (applied before) is fine.
      return fxfiles::Contains(*data, to) ? std::string() : "its state does not contain " + from;
    case fxfiles::RewriteStatus::Unsupported:
      return "it stores the path in a binary format that cannot be changed safely";
    case fxfiles::RewriteStatus::Ok: break;
  }
  if (!TrackFX_SetNamedConfigParm(tr, fx.index, parm, base64::Encode(r.data).c_str()))
    return "it did not accept the changed state";
  const auto back = GetParm(tr, fx.index, parm);
  const auto backData = back ? base64::Decode(*back) : std::nullopt;
  if (!backData || !fxfiles::Contains(*backData, to)) return "it did not keep the new path " + to;
  return {};
}

std::string Registrations(MediaTrack* tr) {
  if (!tr) return {};
  std::vector<char> buf(1u << 16);
  if (!GetSetMediaTrackInfo_String(tr, fxfiles::kExtKey, buf.data(), false)) return {};
  return std::string(buf.data(), strnlen(buf.data(), buf.size()));
}

void SetRegistrations(MediaTrack* tr, const std::string& value) {
  if (!tr || Registrations(tr) == value) return;
  std::string v = value;
  v.push_back('\0');
  GetSetMediaTrackInfo_String(tr, fxfiles::kExtKey, v.data(), true);
}

}  // namespace reacollab::plugin::fx
