#pragma once

// The current REAPER project as seen by the sync engine. Main thread only.

#include <vector>

#include "core/sync_engine.h"

class MediaTrack;  // as declared in reaper_plugin.h

namespace reacollab::plugin {

class ReaperProject : public Project {
 public:
  int ChangeCount() override;
  std::map<std::string, LocalObject> ReadAll() override;
  void Apply(const std::vector<Change>& changes) override;
  std::string DisplayName(const proto::ObjectRef& o) override;

 private:
  std::string ReadChunk(MediaTrack* tr);
  void ApplyTrackList(const std::string& state);
  std::vector<char> buf_;
};

}  // namespace reacollab::plugin
