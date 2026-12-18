#pragma once

// Remote rendering (ARCHITECTURE.md §12.5): a participant who has all plug-ins of a track
// renders its output for those who miss one of them. The result is a synced object of type
// `render` (id: the track's GUID):
//
//   <RENDER
//   INPUT <sha256 of what the audio was rendered from>
//   LENGTH 93.5
//   RATE 48000
//   BY <user id of the renderer>
//   <SOURCE WAVE
//   FILE "media/<sha256>/<file name>"
//   >
//   >
//
// The audio is a media file (§11): uploaded before the transaction, downloaded by everyone.
// Participants without the plug-in play it on a local proxy track and mute the real track
// locally; the real track (items, MIDI, plug-in state) stays shared and editable.

#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "core/media.h"
#include "core/plugins.h"
#include "core/protocol.h"

namespace reacollab::render {

inline constexpr const char* kType = "render";

proto::ObjectRef Ref(const std::string& trackGuid);
bool IsRender(const proto::ObjectRef& o);

struct Render {
  std::string input;
  media::Ref audio;
  double length = 0;  // seconds from the project start
  int rate = 0;
  std::string renderer;  // user id
  bool operator==(const Render&) const = default;
};

std::string Format(const Render& r);
std::optional<Render> Parse(std::string_view state);

// GUIDs of the tracks that send into a (normalized) track state (AUXRECV), sorted, unique.
std::vector<std::string> Senders(std::string_view trackState);
// The track's own mute flag (MUTESOLO), and the state with it replaced.
std::optional<bool> Muted(std::string_view trackState);
std::string WithMute(std::string_view trackState, bool mute);

// What a render depends on: the track, the tempo map and the tracks sending into it (their
// server state hashes; senders by GUID).
// The track state without its fader and mute (VOLPAN, MUTESOLO): renders are pre-fader, the
// machine that plays a render applies the track's fader itself.
std::string SoundHash(std::string_view trackState);
std::string InputHash(const std::string& trackHash, const std::string& tempoHash,
                      const std::map<std::string, std::string>& senderHashes);

// Does a manifest have every plug-in these FX need? (FX without a format are REAPER's own.)
std::vector<plugins::FxUse> MissingFx(const std::vector<plugins::FxUse>& fx, const proto::UserManifest& m);

// ---------------------------------------------------------------------------
// Planning: who needs a render, who renders, what this machine plays.
// ---------------------------------------------------------------------------

struct PlanInput {
  std::string me;
  std::set<std::string> online;                          // user ids, including me
  std::map<std::string, proto::UserManifest> manifests;  // by user id, including mine
  struct Track {
    std::string state;       // server state
    std::string hash;
    std::string lastAuthor;  // "" when unknown
  };
  std::map<std::string, Track> tracks;  // by GUID
  std::string tempoHash;
  std::map<std::string, Render> renders;  // by track GUID (server)
};

enum class Status {
  Current,     // the render matches the track
  Updating,    // out of date; the renderer is online and renders again
  Waiting,     // no render yet; the renderer is online
  NoRenderer,  // nobody online can render it (the last render, if any, is out of date)
};
const char* ToString(Status s);

struct TrackPlan {
  std::string guid;
  std::string input;
  std::string renderer;              // "" when nobody online can render it
  std::vector<std::string> needers;  // online users who miss a plug-in of it
  std::vector<plugins::FxUse> missingHere;  // the plug-ins this machine misses
  bool sharedMute = false;           // the track's mute flag in the shared state
  std::optional<Render> render;
  Status status = Status::Waiting;
  bool MissingHere() const { return !missingHere.empty(); }
};

struct Plan {
  std::vector<TrackPlan> tracks;      // tracks someone online cannot play
  std::vector<std::string> toRender;  // GUIDs I render: I am their renderer and they are out of date
  std::vector<std::string> toDelete;  // render objects of deleted tracks (I clean up)
  const TrackPlan* Find(const std::string& guid) const;
};

// The renderer of a track is its last editor if they can render it, otherwise the capable
// online user with the smallest id. Everyone computes the same plan from the same states.
Plan MakePlan(const PlanInput& in);

}  // namespace reacollab::render
