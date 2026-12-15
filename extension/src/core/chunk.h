#pragma once

// Track state chunks (RPPXML from GetTrackStateChunk) <-> sync states (ARCHITECTURE.md §5.2).
//
// Normalize() removes what must not sync:
//  - UI-only data: item selection, track height, folder collapse state, FX window
//    positions/visibility, envelope lane height and point selection;
//  - machine-specific data: record arm/input (REC), hardware outputs (HWOUT, MIDIOUT),
//    folder structure (ISBUS; it is part of the `tracklist` object), and for the master
//    its GUID.
// It rewrites AUXRECV source track indices to GUIDs. Denormalize() reverses that for
// the local project and puts the local values of the removed track-level lines back.
// The lists were built by diffing chunks before and after pure UI actions in REAPER 7.39
// (see tests/fixtures).

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace reacollab::chunk {

enum class Kind { Track, Master };

using IndexToGuid = std::function<std::optional<std::string>(int index)>;
using GuidToIndex = std::function<std::optional<int>(const std::string& guid)>;

std::string Normalize(std::string_view raw, Kind kind, const IndexToGuid& indexToGuid);

// `localRaw` is the track's current chunk (empty for a new track).
std::string Denormalize(std::string_view state, Kind kind, std::string_view localRaw,
                        const GuidToIndex& guidToIndex);

// GUIDs of the media items in a state (IGUID lines).
std::set<std::string> ItemGuids(std::string_view state);

}  // namespace reacollab::chunk
