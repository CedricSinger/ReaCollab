#pragma once

// The current REAPER project as seen by the sync engine. Main thread only.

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

 private:
  std::string ReadChunk(MediaTrack* tr);
  void ApplyTrackList(const std::string& state);
  std::string ProjectDir();
  std::vector<char> buf_;
  net::MediaLibrary& media_;
};

}  // namespace reacollab::plugin
