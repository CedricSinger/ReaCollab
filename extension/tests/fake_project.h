#pragma once

// In-memory stand-in for a REAPER project (tests only). States are opaque strings except
// the tracklist, which follows the real format.

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/project_state.h"
#include "core/sync_engine.h"

struct FakeProject : reacollab::Project {
  struct Track {
    std::string guid;
    int depth = 0;
    std::string state;
  };
  std::vector<Track> tracks;
  std::map<std::string, std::string> globals = {
      {"master", "MASTER vol=1\n"}, {"tempo", "TEMPO 1\nBPM 120\n"}, {"markers", "MARKERS 1\n"}};
  std::map<std::string, std::string> renders;  // track GUID -> render object state (§12.5)
  int count = 0;
  int applies = 0;
  std::set<std::string> incomplete;  // track GUIDs whose media is "still being hashed"

  int ChangeCount() override { return count; }

  std::map<std::string, reacollab::LocalObject> ReadAll() override {
    using reacollab::proto::ObjectRef;
    std::map<std::string, reacollab::LocalObject> m;
    std::vector<reacollab::state::TrackListEntry> list;
    for (const auto& t : tracks) {
      list.push_back({t.guid, t.depth});
      const auto ref = ObjectRef::Track(t.guid);
      m[ref.Key()] = {ref, t.state, incomplete.count(t.guid) > 0};
    }
    const ObjectRef tl{"tracklist", "tracklist"};
    m[tl.Key()] = {tl, reacollab::state::FormatTrackList(list)};
    for (const auto& [type, st] : globals) {
      const ObjectRef r{type, type};
      m[r.Key()] = {r, st};
    }
    for (const auto& [guid, st] : renders) {
      const ObjectRef r{"render", guid};
      m[r.Key()] = {r, st};
    }
    return m;
  }

  void Apply(const std::vector<reacollab::Change>& changes) override {
    ++applies;
    ++count;
    for (const auto& c : changes) {
      if (c.object.type != "tracklist" || !c.state) continue;
      auto list = reacollab::state::ParseTrackList(*c.state);
      std::vector<Track> next;
      for (const auto& e : *list) {
        auto it = Find(e.guid);
        next.push_back(it != tracks.end() ? *it : Track{e.guid, 0, "EMPTY\n"});
        next.back().depth = e.folderDepth;
      }
      for (const auto& t : tracks)
        if (std::none_of(next.begin(), next.end(), [&](const Track& n) { return n.guid == t.guid; }))
          next.push_back(t);
      tracks = next;
    }
    for (const auto& c : changes) {
      if (c.object.type == "track") {
        auto it = Find(c.object.id);
        if (!c.state) {
          if (it != tracks.end()) tracks.erase(it);
        } else if (it != tracks.end()) {
          it->state = *c.state;
        } else {
          tracks.push_back({c.object.id, 0, *c.state});
        }
      } else if (c.object.type == "render") {
        if (c.state) renders[c.object.id] = *c.state;
        else renders.erase(c.object.id);
      } else if (c.object.type != "tracklist" && c.state) {
        globals[c.object.type] = *c.state;
      }
    }
  }

  std::string DisplayName(const reacollab::proto::ObjectRef& o) override { return o.Key(); }

  std::string undoLabel;
  std::string UndoLabel() override { return undoLabel; }

  std::vector<std::pair<reacollab::proto::ObjectRef, std::string>> warnings;  // reported by the next Apply
  std::vector<std::pair<reacollab::proto::ObjectRef, std::string>> TakeWarnings() override {
    auto w = std::move(warnings);
    warnings.clear();
    return w;
  }

  // User actions.
  std::vector<Track>::iterator Find(const std::string& guid) {
    return std::find_if(tracks.begin(), tracks.end(), [&](const Track& t) { return t.guid == guid; });
  }
  std::string State(const std::string& guid) {
    auto it = Find(guid);
    return it == tracks.end() ? std::string{} : it->state;
  }
  void Edit(const std::string& guid, const std::string& state) {
    Find(guid)->state = state;
    ++count;
  }
  void AddTrack(const std::string& guid, const std::string& state) {
    tracks.push_back({guid, 0, state});
    ++count;
  }
  void RemoveTrack(const std::string& guid) {
    tracks.erase(Find(guid));
    ++count;
  }
};
