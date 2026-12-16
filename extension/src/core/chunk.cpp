#include "core/chunk.h"

#include <cstdlib>
#include <vector>

namespace reacollab::chunk {

namespace {

std::string_view Trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

std::string_view FirstToken(std::string_view line) {
  const size_t sp = line.find(' ');
  return sp == std::string_view::npos ? line : line.substr(0, sp);
}

// Calls f(line) for every line, without the line break and surrounding blanks.
template <typename F>
void ForEachLine(std::string_view text, F f) {
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) nl = text.size();
    f(Trim(text.substr(pos, nl - pos)));
    pos = nl + 1;
  }
}

std::vector<std::string_view> Split(std::string_view line) {
  std::vector<std::string_view> out;
  size_t pos = 0;
  while (pos < line.size()) {
    size_t sp = line.find(' ', pos);
    if (sp == std::string_view::npos) sp = line.size();
    if (sp > pos) out.push_back(line.substr(pos, sp - pos));
    pos = sp + 1;
  }
  return out;
}

bool IsTrackLocal(std::string_view tok, Kind kind) {
  return tok == "ISBUS" || tok == "BUSCOMP" || tok == "TRACKHEIGHT" || tok == "REC" ||
         tok == "HWOUT" || tok == "MIDIOUT" || tok == "SEL" ||
         (kind == Kind::Master && tok == "TRACKID");
}

bool IsFxChainUi(std::string_view tok) {
  return tok == "WNDRECT" || tok == "SHOW" || tok == "LASTSEL" || tok == "DOCKED" ||
         tok == "FLOAT" || tok == "FLOATPOS";
}

bool IsEnvelope(std::string_view tag) { return tag.find("ENV") != std::string_view::npos; }
bool IsFxChain(std::string_view tag) { return tag == "FXCHAIN" || tag == "FXCHAIN_REC"; }

// Block structure: "<TAG ..." opens a block, ">" closes it.
struct Walker {
  std::vector<std::string> stack;

  // Returns the tag a line opens, or empty.
  static std::string_view Opens(std::string_view line) {
    if (line.empty() || line.front() != '<') return {};
    return FirstToken(line.substr(1));
  }
  void Feed(std::string_view line) {
    if (auto tag = Opens(line); !tag.empty()) stack.emplace_back(tag);
    else if (line == ">" && !stack.empty()) stack.pop_back();
  }
  std::string_view Top() const { return stack.empty() ? std::string_view{} : stack.back(); }
};

// PT time value shape [tension [selected [...]]]: clear the selection flag, drop
// trailing default fields so selected and never-selected points look the same.
std::string NormalizePoint(std::string_view line) {
  auto t = Split(line);
  std::vector<std::string> f(t.begin(), t.end());
  if (f.size() > 5) f[5] = "0";
  while (f.size() > 4 && f.back() == "0") f.pop_back();
  std::string out;
  for (size_t i = 0; i < f.size(); ++i) out += (i ? " " : "") + f[i];
  return out;
}

// Replaces the first field after the keyword ("AUXRECV <src> ...").
std::optional<std::string> MapAuxRecv(std::string_view line,
                                      const std::function<std::optional<std::string>(std::string_view)>& map) {
  const size_t a = line.find(' ');
  if (a == std::string_view::npos) return std::nullopt;
  size_t b = line.find(' ', a + 1);
  if (b == std::string_view::npos) b = line.size();
  auto mapped = map(line.substr(a + 1, b - a - 1));
  if (!mapped) return std::nullopt;
  return std::string(line.substr(0, a + 1)) + *mapped + std::string(line.substr(b));
}

// `FILE "<path>" [rest]` in a SOURCE block. REAPER quotes strings with ", or with ' or `
// when the string contains a ".
struct FileLine {
  std::string path;
  std::string_view rest;  // everything after the path, as written
};

std::optional<FileLine> ParseFileLine(std::string_view line) {
  if (line.substr(0, 5) != "FILE ") return std::nullopt;
  std::string_view v = Trim(line.substr(5));
  if (v.empty()) return std::nullopt;
  const char q = v.front();
  if (q == '"' || q == '\'' || q == '`') {
    const size_t end = v.find(q, 1);
    if (end == std::string_view::npos) return std::nullopt;
    return FileLine{std::string(v.substr(1, end - 1)), v.substr(end + 1)};
  }
  const size_t sp = v.find(' ');
  if (sp == std::string_view::npos) return FileLine{std::string(v), {}};
  return FileLine{std::string(v.substr(0, sp)), v.substr(sp)};
}

std::string Quote(std::string_view s) {
  for (char q : {'"', '\'', '`'})
    if (s.find(q) == std::string_view::npos) return q + std::string(s) + q;
  return '"' + std::string(s) + '"';  // cannot be represented exactly; never happens for paths
}

bool IsSourceFile(const Walker& w, std::string_view tok) { return tok == "FILE" && w.Top() == "SOURCE"; }

}  // namespace

std::string Normalize(std::string_view raw, Kind kind, const IndexToGuid& indexToGuid,
                      const PathToRef& pathToRef) {
  std::string out;
  out.reserve(raw.size());
  Walker w;
  ForEachLine(raw, [&](std::string_view line) {
    if (line.empty()) return;
    const std::string_view tok = FirstToken(line);
    const std::string_view top = w.Top();
    std::string replaced;
    bool drop = false;
    if (w.stack.size() == 1 && top == "TRACK") {
      if (IsTrackLocal(tok, kind) || tok == "RCFXFILES") drop = true;
      else if (tok == "AUXRECV") {
        auto m = MapAuxRecv(line, [&](std::string_view idx) -> std::optional<std::string> {
          char* end = nullptr;
          const std::string s(idx);
          const long i = std::strtol(s.c_str(), &end, 10);
          if (end == s.c_str() || *end) return std::nullopt;
          return indexToGuid ? indexToGuid(int(i)) : std::nullopt;
        });
        if (m) replaced = *m;
      }
    } else if (IsFxChain(top)) {
      drop = IsFxChainUi(tok);
    } else if (top == "EXT") {
      drop = tok == "reacollab_fxfiles";  // P_EXT; synced as RCFXFILES (core/fxfiles.h)
    } else if (top == "ITEM") {
      drop = tok == "SEL";
    } else if (IsEnvelope(top)) {
      if (tok == "LANEHEIGHT") drop = true;
      else if (tok == "PT") replaced = NormalizePoint(line);
    } else if (pathToRef && IsSourceFile(w, tok)) {
      if (auto f = ParseFileLine(line))
        if (auto ref = pathToRef(f->path)) replaced = "FILE " + Quote(media::FormatRef(*ref)) + std::string(f->rest);
    }
    w.Feed(line);
    if (drop) return;
    out += replaced.empty() ? line : std::string_view(replaced);
    out += '\n';
  });
  return out;
}

std::string Denormalize(std::string_view state, Kind kind, std::string_view localRaw,
                        const GuidToIndex& guidToIndex, const RefToPath& refToPath) {
  // Local values of the lines Normalize() removed at track level.
  std::string preserved;
  {
    Walker w;
    ForEachLine(localRaw, [&](std::string_view line) {
      if (line.empty()) return;
      if (w.stack.size() == 1 && w.Top() == "TRACK" && IsTrackLocal(FirstToken(line), kind)) {
        preserved += line;
        preserved += '\n';
      }
      w.Feed(line);
    });
  }

  std::string out;
  out.reserve(state.size() + preserved.size());
  Walker w;
  bool inserted = false;
  ForEachLine(state, [&](std::string_view line) {
    if (line.empty()) return;
    std::string replaced;
    if (w.stack.size() == 1 && w.Top() == "TRACK" && FirstToken(line) == "RCFXFILES") {
      w.Feed(line);  // ReaCollab's own line (plugin files): applied through the API
      return;
    }
    if (w.stack.size() == 1 && w.Top() == "TRACK" && FirstToken(line) == "AUXRECV") {
      auto m = MapAuxRecv(line, [&](std::string_view guid) -> std::optional<std::string> {
        auto idx = guidToIndex ? guidToIndex(std::string(guid)) : std::nullopt;
        if (!idx) return std::nullopt;
        return std::to_string(*idx);
      });
      if (!m) {  // the source track does not exist here: drop the send
        w.Feed(line);
        return;
      }
      replaced = *m;
    } else if (refToPath && IsSourceFile(w, FirstToken(line))) {
      if (auto f = ParseFileLine(line))
        if (auto ref = media::ParseRef(f->path))
          if (auto path = refToPath(*ref)) replaced = "FILE " + Quote(*path) + std::string(f->rest);
    }
    w.Feed(line);
    out += replaced.empty() ? line : std::string_view(replaced);
    out += '\n';
    if (!inserted && w.stack.size() == 1) {  // right after the "<TRACK" header
      out += preserved;
      inserted = true;
    }
  });
  return out;
}

std::set<std::string> ItemGuids(std::string_view state) {
  std::set<std::string> out;
  ForEachLine(state, [&](std::string_view line) {
    if (FirstToken(line) == "IGUID" && line.size() > 6) out.emplace(Trim(line.substr(6)));
  });
  return out;
}

std::set<std::string> MediaPaths(std::string_view raw) {
  std::set<std::string> out;
  Walker w;
  ForEachLine(raw, [&](std::string_view line) {
    if (IsSourceFile(w, FirstToken(line)))
      if (auto f = ParseFileLine(line)) out.insert(f->path);
    w.Feed(line);
  });
  return out;
}

std::map<std::string, std::string> MediaRefs(std::string_view state) {
  std::map<std::string, std::string> out;
  Walker w;
  ForEachLine(state, [&](std::string_view line) {
    if (IsSourceFile(w, FirstToken(line)))
      if (auto f = ParseFileLine(line))
        if (auto ref = media::ParseRef(f->path)) out.emplace(ref->hash, ref->fileName);
    w.Feed(line);
  });
  return out;
}

}  // namespace reacollab::chunk
