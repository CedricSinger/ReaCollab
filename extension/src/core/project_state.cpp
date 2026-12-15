#include "core/project_state.h"

#include <cstdio>
#include <cstdlib>

namespace reacollab::state {

namespace {

std::string Num(double v) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "%.12g", v == 0 ? 0.0 : v);  // no "-0"
  return buf;
}

std::vector<std::string_view> Lines(std::string_view text) {
  std::vector<std::string_view> out;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) nl = text.size();
    auto line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (!line.empty()) out.push_back(line);
    pos = nl + 1;
  }
  return out;
}

// Splits off `n` space-separated fields; the remainder (possibly with spaces) goes to *rest.
std::optional<std::vector<std::string>> Fields(std::string_view line, size_t n, std::string* rest = nullptr) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (out.size() < n) {
    if (pos >= line.size()) return std::nullopt;
    size_t sp = line.find(' ', pos);
    if (sp == std::string_view::npos) sp = line.size();
    out.emplace_back(line.substr(pos, sp - pos));
    pos = sp + 1;
  }
  if (rest) *rest = pos < line.size() ? std::string(line.substr(pos)) : std::string{};
  else if (pos < line.size()) return std::nullopt;
  return out;
}

bool ToDouble(const std::string& s, double* v) {
  char* end = nullptr;
  *v = std::strtod(s.c_str(), &end);
  return end != s.c_str() && *end == 0;
}

bool ToInt(const std::string& s, int* v) {
  char* end = nullptr;
  const long l = std::strtol(s.c_str(), &end, 10);
  *v = int(l);
  return end != s.c_str() && *end == 0;
}

std::string OneLine(std::string s) {
  for (char& c : s)
    if (c == '\n' || c == '\r') c = ' ';
  return s;
}

}  // namespace

std::string FormatTrackList(const std::vector<TrackListEntry>& tracks) {
  std::string out = "TRACKLIST 1\n";
  for (const auto& t : tracks) out += "T " + t.guid + " " + std::to_string(t.folderDepth) + "\n";
  return out;
}

std::optional<std::vector<TrackListEntry>> ParseTrackList(std::string_view text) {
  auto lines = Lines(text);
  if (lines.empty() || lines[0] != "TRACKLIST 1") return std::nullopt;
  std::vector<TrackListEntry> out;
  for (size_t i = 1; i < lines.size(); ++i) {
    auto f = Fields(lines[i], 3);
    if (!f || (*f)[0] != "T") return std::nullopt;
    TrackListEntry e;
    e.guid = (*f)[1];
    if (!ToInt((*f)[2], &e.folderDepth)) return std::nullopt;
    out.push_back(std::move(e));
  }
  return out;
}

std::string FormatTempo(const TempoMap& t) {
  std::string out = "TEMPO 1\nBPM " + Num(t.bpm) + "\n";
  for (const auto& m : t.markers)
    out += "M " + Num(m.time) + " " + Num(m.bpm) + " " + std::to_string(m.num) + " " +
           std::to_string(m.denom) + " " + (m.linear ? "1" : "0") + "\n";
  return out;
}

std::optional<TempoMap> ParseTempo(std::string_view text) {
  auto lines = Lines(text);
  if (lines.size() < 2 || lines[0] != "TEMPO 1") return std::nullopt;
  TempoMap t;
  auto b = Fields(lines[1], 2);
  if (!b || (*b)[0] != "BPM" || !ToDouble((*b)[1], &t.bpm)) return std::nullopt;
  for (size_t i = 2; i < lines.size(); ++i) {
    auto f = Fields(lines[i], 6);
    if (!f || (*f)[0] != "M") return std::nullopt;
    TempoMarker m;
    int lin = 0;
    if (!ToDouble((*f)[1], &m.time) || !ToDouble((*f)[2], &m.bpm) || !ToInt((*f)[3], &m.num) ||
        !ToInt((*f)[4], &m.denom) || !ToInt((*f)[5], &lin))
      return std::nullopt;
    m.linear = lin != 0;
    t.markers.push_back(m);
  }
  return t;
}

std::string FormatMarkers(const std::vector<Marker>& markers) {
  std::string out = "MARKERS 1\n";
  for (const auto& m : markers)
    out += std::string(m.region ? "R " : "M ") + std::to_string(m.number) + " " + Num(m.pos) + " " +
           Num(m.region ? m.end : 0) + " " + std::to_string(m.color) + " " + OneLine(m.name) + "\n";
  return out;
}

std::optional<std::vector<Marker>> ParseMarkers(std::string_view text) {
  auto lines = Lines(text);
  if (lines.empty() || lines[0] != "MARKERS 1") return std::nullopt;
  std::vector<Marker> out;
  for (size_t i = 1; i < lines.size(); ++i) {
    std::string rest;
    auto f = Fields(lines[i], 5, &rest);
    if (!f || ((*f)[0] != "M" && (*f)[0] != "R")) return std::nullopt;
    Marker m;
    m.region = (*f)[0] == "R";
    if (!ToInt((*f)[1], &m.number) || !ToDouble((*f)[2], &m.pos) || !ToDouble((*f)[3], &m.end) ||
        !ToInt((*f)[4], &m.color))
      return std::nullopt;
    m.name = rest;
    out.push_back(std::move(m));
  }
  return out;
}

}  // namespace reacollab::state
