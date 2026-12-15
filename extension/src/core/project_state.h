#pragma once

// Text states of the global objects `tracklist`, `tempo` and `markers` (ARCHITECTURE.md §5.1).
// One record per line, numbers printed with %.12g so equal values give equal text.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace reacollab::state {

struct TrackListEntry {
  std::string guid;
  int folderDepth = 0;  // I_FOLDERDEPTH
  bool operator==(const TrackListEntry&) const = default;
};
std::string FormatTrackList(const std::vector<TrackListEntry>& tracks);
std::optional<std::vector<TrackListEntry>> ParseTrackList(std::string_view text);

struct TempoMarker {
  double time = 0;
  double bpm = 120;
  int num = 0;  // time signature, 0 = unchanged
  int denom = 0;
  bool linear = false;
  bool operator==(const TempoMarker&) const = default;
};
struct TempoMap {
  double bpm = 120;  // project tempo (used when there are no markers)
  std::vector<TempoMarker> markers;
  bool operator==(const TempoMap&) const = default;
};
std::string FormatTempo(const TempoMap& t);
std::optional<TempoMap> ParseTempo(std::string_view text);

struct Marker {
  bool region = false;
  double pos = 0;
  double end = 0;
  int number = 0;  // displayed marker/region number
  int color = 0;
  std::string name;
  bool operator==(const Marker&) const = default;
};
std::string FormatMarkers(const std::vector<Marker>& markers);
std::optional<std::vector<Marker>> ParseMarkers(std::string_view text);

}  // namespace reacollab::state
