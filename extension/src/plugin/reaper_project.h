#pragma once

// The current REAPER project as seen by the sync engine. Main thread only.

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/sync_engine.h"
#include "net/media_library.h"

class MediaTrack;  // as declared in reaper_plugin.h

namespace reacollab::plugin {

class ReaperProject : public Project {
 public:
  // Media paths are mapped to references (and back) through it.
  explicit ReaperProject(net::MediaLibrary& media) : media_(media) {}

  int ChangeCount() override;
  std::map<std::string, LocalObject> ReadAll() override;
  void Apply(const std::vector<Change>& changes) override;
  std::string DisplayName(const proto::ObjectRef& o) override;
  std::string UndoLabel() override;
  std::vector<std::pair<proto::ObjectRef, std::string>> TakeWarnings() override;

  // Render objects (§12.5) are kept in memory only: they are shared, but not part of the
  // REAPER project. track GUID -> state.
  const std::map<std::string, std::string>& Renders() const { return renders_; }
  void SetRender(const std::string& trackGuid, const std::optional<std::string>& state);

  // Tracks muted here because a proxy plays their rendered audio (§12.5): the shared mute to
  // report for them. Kept here as well as on the proxy, so that deleting the proxy by hand
  // does not send the local mute to everyone.
  const std::map<std::string, bool>& SharedMutes() const { return sharedMute_; }
  void SetSharedMute(const std::string& trackGuid, bool mute) { sharedMute_[trackGuid] = mute; }
  void ReleaseMute(const std::string& trackGuid) { sharedMute_.erase(trackGuid); }

  // Sets the tracks that use the plugin again, so that REAPER loads an FX that was offline
  // (missing when the track was loaded) now that the plugin is installed.
  void ReloadTracksUsing(const proto::PluginEntry& plugin);

 private:
  std::string ReadChunk(MediaTrack* tr);
  void ApplyTrackList(const std::string& state);
  std::string ProjectDir();
  std::string AttachFxFiles(MediaTrack* tr, std::string state, bool& incomplete);
  void LinkFxFiles(MediaTrack* tr, const proto::ObjectRef& obj, const std::string& state);
  std::vector<std::pair<proto::ObjectRef, std::string>> warnings_;
  std::map<std::string, std::string> renders_;
  std::map<std::string, bool> sharedMute_;
  std::vector<char> buf_;
  net::MediaLibrary& media_;
};

}  // namespace reacollab::plugin
