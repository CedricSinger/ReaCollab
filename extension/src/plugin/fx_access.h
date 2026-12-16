#pragma once

// FX on REAPER tracks, for plugin data files (ARCHITECTURE.md §12.4): finding an FX by its
// FXID, reading the paths in its state and replacing one path by another. Main thread only.
//
// The plugin state is read and written through TrackFX_Get/SetNamedConfigParm: vst_chunk
// (VST2, VST3) or clap_chunk (CLAP), base64; ReaSamplOmatic5000 through its FILEx values.

#include <optional>
#include <string>
#include <vector>

class MediaTrack;  // as declared in reaper_plugin.h

namespace reacollab::plugin::fx {

struct Info {
  int index = -1;          // for the TrackFX_* API (input FX have 0x1000000 added)
  std::string guid;        // FXID
  std::string name;        // as shown in the FX chain
  std::string type;        // fx_type: VST, VST3, CLAP, JS, ...
  bool rs5k = false;
};

// The FX of a track (chain and input FX; not inside containers).
std::vector<Info> List(MediaTrack* tr);
MediaTrack* TrackByGuid(const std::string& guid);
std::string TrackGuid(MediaTrack* tr);
std::optional<Info> Find(MediaTrack* tr, const std::string& guid);

// Can the paths in this FX's state be read and replaced at all?
bool Readable(const Info& fx);

// Paths in the FX's state that exist on this machine (the candidates for "Plugin files…").
std::vector<std::string> Paths(MediaTrack* tr, const Info& fx);

// Replaces `from` by `to` in the FX's state and reads it back. Returns "" on success, or a
// sentence for the user (not found, layout not supported, plug-in did not accept it).
std::string ReplacePath(MediaTrack* tr, const Info& fx, const std::string& from, const std::string& to);

// The P_EXT registrations of a track (fxfiles::Format value).
std::string Registrations(MediaTrack* tr);
void SetRegistrations(MediaTrack* tr, const std::string& value);

}  // namespace reacollab::plugin::fx
