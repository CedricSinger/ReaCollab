#include "core/render.h"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <sstream>

#include "core/chunk.h"
#include "core/sha256.h"

namespace reacollab::render {

namespace {

// Calls f(line, depth) for each line; depth 1 = directly inside the outermost block.
template <typename F>
void ForEachLine(std::string_view s, F f) {
  int depth = 0;
  size_t start = 0;
  while (start < s.size()) {
    size_t end = s.find('\n', start);
    if (end == std::string_view::npos) end = s.size();
    std::string_view line = s.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    const std::string_view t = line.substr(i);
    if (!t.empty() && t[0] == '>') {
      --depth;
      f(t, depth, start + i, end);
    } else {
      f(t, depth, start + i, end);
      if (!t.empty() && t[0] == '<') ++depth;
    }
    start = end + 1;
  }
}

std::string_view Token(std::string_view line, size_t n) {
  size_t i = 0;
  for (size_t k = 0;; ++k) {
    while (i < line.size() && line[i] == ' ') ++i;
    const size_t b = i;
    while (i < line.size() && line[i] != ' ') ++i;
    if (k == n) return line.substr(b, i - b);
    if (i >= line.size()) return {};
  }
}

std::string FormatNumber(double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.6f", v);
  std::string s = buf;
  while (!s.empty() && s.back() == '0') s.pop_back();
  if (!s.empty() && s.back() == '.') s.pop_back();
  return s;
}

}  // namespace

proto::ObjectRef Ref(const std::string& trackGuid) { return {kType, trackGuid}; }
bool IsRender(const proto::ObjectRef& o) { return o.type == kType; }

std::string Format(const Render& r) {
  std::string s = "<RENDER\n";
  s += "INPUT " + r.input + "\n";
  s += "LENGTH " + FormatNumber(r.length) + "\n";
  s += "RATE " + std::to_string(r.rate) + "\n";
  s += "BY " + r.renderer + "\n";
  s += "<SOURCE WAVE\nFILE \"" + media::FormatRef(r.audio) + "\"\n>\n>\n";
  return s;
}

std::optional<Render> Parse(std::string_view state) {
  if (state.substr(0, 7) != "<RENDER") return std::nullopt;
  Render r;
  ForEachLine(state, [&](std::string_view line, int depth, size_t, size_t) {
    if (depth != 1) return;
    const auto key = Token(line, 0);
    const std::string v(Token(line, 1));
    if (key == "INPUT") r.input = v;
    else if (key == "LENGTH") r.length = std::strtod(v.c_str(), nullptr);
    else if (key == "RATE") r.rate = std::atoi(v.c_str());
    else if (key == "BY") r.renderer = v;
  });
  const auto refs = chunk::MediaRefs(state);
  if (refs.size() != 1 || !media::IsHash(r.input) || r.length <= 0) return std::nullopt;
  r.audio = {refs.begin()->first, refs.begin()->second};
  return r;
}

std::vector<std::string> Senders(std::string_view trackState) {
  std::set<std::string> out;
  ForEachLine(trackState, [&](std::string_view line, int depth, size_t, size_t) {
    if (depth != 1 || Token(line, 0) != "AUXRECV") return;
    const auto src = Token(line, 1);
    if (!src.empty() && src.front() == '{') out.emplace(src);
  });
  return {out.begin(), out.end()};
}

std::optional<bool> Muted(std::string_view trackState) {
  std::optional<bool> out;
  ForEachLine(trackState, [&](std::string_view line, int depth, size_t, size_t) {
    if (depth == 1 && !out && Token(line, 0) == "MUTESOLO") out = Token(line, 1) != "0" && !Token(line, 1).empty();
  });
  return out;
}

std::string WithMute(std::string_view trackState, bool mute) {
  std::string out(trackState);
  std::optional<std::pair<size_t, size_t>> at;  // position and length of the flag
  ForEachLine(trackState, [&](std::string_view line, int depth, size_t begin, size_t) {
    if (depth != 1 || at || Token(line, 0) != "MUTESOLO") return;
    const auto flag = Token(line, 1);
    if (flag.empty()) return;
    at = std::pair{begin + size_t(flag.data() - line.data()), flag.size()};
  });
  if (at) out.replace(at->first, at->second, mute ? "1" : "0");
  return out;
}

std::string SoundHash(std::string_view trackState) {
  std::string kept;
  kept.reserve(trackState.size());
  ForEachLine(trackState, [&](std::string_view line, int depth, size_t, size_t) {
    if (depth == 1 && (Token(line, 0) == "VOLPAN" || Token(line, 0) == "MUTESOLO")) return;
    kept.append(line);
    kept.push_back('\n');
  });
  return Sha256Hex(kept);
}

std::string InputHash(const std::string& trackHash, const std::string& tempoHash,
                      const std::map<std::string, std::string>& senderHashes) {
  std::string s = "track " + trackHash + "\ntempo " + tempoHash + "\n";
  for (const auto& [guid, h] : senderHashes) s += "send " + guid + " " + h + "\n";
  return Sha256Hex(s);
}

std::vector<plugins::FxUse> MissingFx(const std::vector<plugins::FxUse>& fx, const proto::UserManifest& m) {
  std::vector<plugins::FxUse> out;
  for (const auto& f : fx)
    if (!f.format.empty() && !plugins::Find(m.plugins, f) &&
        std::find(out.begin(), out.end(), f) == out.end())
      out.push_back(f);
  return out;
}

const char* ToString(Status s) {
  switch (s) {
    case Status::Current: return "current";
    case Status::Updating: return "updating";
    case Status::Waiting: return "waiting";
    case Status::NoRenderer: return "no_renderer";
  }
  return "";
}

const TrackPlan* Plan::Find(const std::string& guid) const {
  for (const auto& t : tracks)
    if (t.guid == guid) return &t;
  return nullptr;
}

Plan MakePlan(const PlanInput& in) {
  Plan plan;
  for (const auto& [guid, track] : in.tracks) {
    const auto fx = plugins::ParseFx(track.state);
    if (fx.empty()) continue;
    TrackPlan tp;
    tp.guid = guid;
    std::set<std::string> capable;
    for (const auto& user : in.online) {
      auto m = in.manifests.find(user);
      if (m == in.manifests.end()) continue;  // unknown: neither needs nor renders
      if (MissingFx(fx, m->second).empty()) capable.insert(user);
      else tp.needers.push_back(user);
    }
    if (auto m = in.manifests.find(in.me); m != in.manifests.end()) tp.missingHere = MissingFx(fx, m->second);
    if (tp.needers.empty()) continue;

    std::map<std::string, std::string> senders;
    for (const auto& s : Senders(track.state))
      if (auto it = in.tracks.find(s); it != in.tracks.end()) senders[s] = it->second.hash;
    tp.input = InputHash(SoundHash(track.state), in.tempoHash, senders);
    tp.sharedMute = Muted(track.state).value_or(false);
    if (capable.count(track.lastAuthor)) tp.renderer = track.lastAuthor;
    else if (!capable.empty()) tp.renderer = *capable.begin();
    if (auto r = in.renders.find(guid); r != in.renders.end()) tp.render = r->second;

    const bool current = tp.render && tp.render->input == tp.input;
    if (current) tp.status = Status::Current;
    else if (tp.renderer.empty()) tp.status = Status::NoRenderer;
    else tp.status = tp.render ? Status::Updating : Status::Waiting;
    if (!current && !tp.renderer.empty() && tp.renderer == in.me) plan.toRender.push_back(guid);
    plan.tracks.push_back(std::move(tp));
  }
  // Renders of deleted tracks: removed by the online user with the smallest id.
  if (!in.online.empty() && *in.online.begin() == in.me)
    for (const auto& [guid, r] : in.renders)
      if (!in.tracks.count(guid)) plan.toDelete.push_back(guid);
  return plan;
}

}  // namespace reacollab::render
