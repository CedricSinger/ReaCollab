#pragma once

// Track state chunks (RPPXML from GetTrackStateChunk) <-> sync states (ARCHITECTURE.md §5.2).
//
// Normalize() removes what must not sync:
//  - UI-only data: item selection, track height, folder collapse state, FX window
//    positions/visibility, envelope lane height and point selection;
//  - machine-specific data: record arm/input (REC), hardware outputs (HWOUT, MIDIOUT),
//    folder structure (ISBUS; it is part of the `tracklist` object), and for the master
//    its GUID.
// It rewrites AUXRECV source track indices to GUIDs, and media file paths (`FILE` in
// `<SOURCE` blocks) to portable references (core/media.h) when `pathToRef` knows them. Denormalize() reverses that for
// the local project and puts the local values of the removed track-level lines back.
// The lists were built by diffing chunks before and after pure UI actions in REAPER 7.39
// (see tests/fixtures).

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include "core/media.h"

namespace reacollab::chunk {

enum class Kind { Track, Master };

using IndexToGuid = std::function<std::optional<std::string>(int index)>;
using GuidToIndex = std::function<std::optional<int>(const std::string& guid)>;

// Media path -> reference; nullopt keeps the path (e.g. a file that does not exist).
using PathToRef = std::function<std::optional<media::Ref>(const std::string& path)>;
// Reference -> local path; nullopt keeps the reference.
using RefToPath = std::function<std::optional<std::string>(const media::Ref& ref)>;

std::string Normalize(std::string_view raw, Kind kind, const IndexToGuid& indexToGuid,
                      const PathToRef& pathToRef = {});

// `localRaw` is the track's current chunk (empty for a new track).
std::string Denormalize(std::string_view state, Kind kind, std::string_view localRaw,
                        const GuidToIndex& guidToIndex, const RefToPath& refToPath = {});

// Media paths in a raw chunk (FILE lines in SOURCE blocks), as written.
std::set<std::string> MediaPaths(std::string_view raw);

// Media referenced by a state: hash -> file name.
std::map<std::string, std::string> MediaRefs(std::string_view state);

// GUIDs of the media items in a state (IGUID lines).
std::set<std::string> ItemGuids(std::string_view state);

}  // namespace reacollab::chunk
