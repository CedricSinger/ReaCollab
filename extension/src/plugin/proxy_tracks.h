#pragma once

// Proxy tracks (ARCHITECTURE.md §12.5): a local track that plays the rendered audio of a
// track whose plug-ins this machine does not have. Never shared: the sync engine, the track
// list and the UI skip them. The proxy's mute is the shared mute of the real track (which is
// muted locally while it has a proxy). Main thread only.

#include <map>
#include <string>

class MediaTrack;  // as declared in reaper_plugin.h

namespace reacollab::plugin::proxy {

// P_EXT keys on the proxy: the real track's GUID and the hash of the audio it plays.
inline constexpr const char* kOriginalKey = "P_EXT:reacollab_proxy";
inline constexpr const char* kAudioKey = "P_EXT:reacollab_proxy_audio";

// The GUID of the real track `tr` stands in for; "" when it is not a proxy.
std::string Original(MediaTrack* tr);
inline bool Is(MediaTrack* tr) { return !Original(tr).empty(); }
// Real track GUID -> its proxy.
std::map<std::string, MediaTrack*> All();

std::string Ext(MediaTrack* tr, const char* key);
void SetExt(MediaTrack* tr, const char* key, const std::string& value);

}  // namespace reacollab::plugin::proxy
