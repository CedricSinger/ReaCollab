#include "core/plugins.h"

#include <algorithm>
#include <cctype>

namespace reacollab::plugins {

namespace {

std::string_view Trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

std::string Lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// Tokens of a chunk line; REAPER quotes with ", ' or ` (whichever the text does not contain).
std::vector<std::string> Tokens(std::string_view line) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && line[i] == ' ') ++i;
    if (i >= line.size()) break;
    const char q = line[i];
    if (q == '"' || q == '\'' || q == '`') {
      const size_t end = line.find(q, i + 1);
      if (end == std::string_view::npos) {
        out.emplace_back(line.substr(i + 1));
        break;
      }
      out.emplace_back(line.substr(i + 1, end - i - 1));
      i = end + 1;
    } else {
      size_t end = line.find(' ', i);
      if (end == std::string_view::npos) end = line.size();
      out.emplace_back(line.substr(i, end - i));
      i = end;
    }
  }
  return out;
}

bool IsFxTag(std::string_view tag) {
  return tag == "VST" || tag == "AU" || tag == "CLAP" || tag == "JS" || tag == "LV2" || tag == "DX";
}

std::string NormalizeJs(std::string_view p) {
  std::string s = Lower(p);
  std::replace(s.begin(), s.end(), '\\', '/');
  if (s.size() > 5 && s.compare(s.size() - 5, 5, ".jsfx") == 0) s.resize(s.size() - 5);
  return s;
}

}  // namespace

std::string JsKey(std::string_view path) { return NormalizeJs(path); }

std::string FxUse::Display() const { return format + (instrument ? "i" : "") + ": " + name; }

ParsedName ParseName(std::string_view n) {
  ParsedName out;
  const size_t colon = n.find(": ");
  if (colon == std::string_view::npos) {
    out.name = std::string(n);
    return out;
  }
  std::string prefix(n.substr(0, colon));
  out.name = std::string(Trim(n.substr(colon + 2)));
  static const char* kFormats[] = {"VST3", "VST", "CLAP", "AU", "JS", "LV2", "DX"};
  for (const char* f : kFormats) {
    const std::string fs = f;
    if (prefix == fs) {
      out.format = fs;
      return out;
    }
    if (prefix == fs + "i") {
      out.format = fs;
      out.instrument = true;
      return out;
    }
  }
  out.name = std::string(n);  // not a format prefix ("Foo: Bar")
  return out;
}

std::string FileKey(std::string_view path) {
  std::string_view p = path;
  // VST2 identifiers may carry the unique id after '<'.
  if (const size_t lt = p.find('<'); lt != std::string_view::npos) p = p.substr(0, lt);
  while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
  if (const size_t slash = p.find_last_of("/\\"); slash != std::string_view::npos) p = p.substr(slash + 1);
  std::string s = Lower(p);
  static const char* kExt[] = {".dll", ".vst3", ".vst", ".dylib", ".so", ".clap", ".component", ".lv2", ".jsfx"};
  for (bool stripped = true; stripped;) {
    stripped = false;
    for (const char* e : kExt) {
      const size_t n = std::char_traits<char>::length(e);
      if (s.size() > n && s.compare(s.size() - n, n, e) == 0) {
        s.resize(s.size() - n);
        stripped = true;
      }
    }
  }
  return s;
}

std::vector<FxUse> ParseFx(std::string_view state) {
  std::vector<FxUse> out;
  std::vector<std::string> stack;  // open block tags
  int chainDepth = -1;             // stack size inside the outermost FXCHAIN
  int lastFx = -1;                 // index in `out` of the FX block that closed last
  size_t lastFxDepth = 0;
  size_t pos = 0;
  while (pos < state.size()) {
    size_t nl = state.find('\n', pos);
    if (nl == std::string_view::npos) nl = state.size();
    const std::string_view line = Trim(state.substr(pos, nl - pos));
    pos = nl + 1;
    if (line.empty()) continue;
    if (line[0] == '<') {
      const size_t sp = line.find(' ');
      const std::string tag(line.substr(1, sp == std::string_view::npos ? std::string_view::npos : sp - 1));
      stack.push_back(tag);
      if ((tag == "FXCHAIN" || tag == "FXCHAIN_REC") && chainDepth < 0) chainDepth = int(stack.size());
      if (chainDepth >= 0 && IsFxTag(tag)) {
        const auto t = Tokens(line.substr(1));
        FxUse u;
        u.format = tag == "VST" ? "VST" : tag;
        if (tag == "JS") {
          u.name = t.size() > 1 ? t[1] : "";
          u.file = u.name;
        } else {
          const ParsedName pn = ParseName(t.size() > 1 ? t[1] : "");
          if (!pn.format.empty()) u.format = pn.format;  // VST3 comes as <VST "VST3: …"
          u.name = pn.name;
          u.instrument = pn.instrument;
          u.file = t.size() > 2 ? t[2] : "";
        }
        out.push_back(std::move(u));
      }
      continue;
    }
    if (line == ">") {
      if (stack.empty()) continue;
      const std::string tag = stack.back();
      stack.pop_back();
      if (chainDepth >= 0 && IsFxTag(tag) && !out.empty()) {
        // The FX's FXID follows its block at the depth of the block's parent. FX blocks hold
        // no other FX, so the block that closed is the last one found.
        lastFx = int(out.size()) - 1;
        lastFxDepth = stack.size();
      }
      if (chainDepth >= 0 && int(stack.size()) < chainDepth) chainDepth = -1;
      continue;
    }
    if (lastFx >= 0 && stack.size() == lastFxDepth && line.substr(0, 5) == "FXID ") {
      out[size_t(lastFx)].guid = std::string(Trim(line.substr(5)));
      lastFx = -1;
    }
  }
  return out;
}

proto::PluginEntry EntryFromInstalled(std::string_view name, std::string_view ident) {
  proto::PluginEntry e;
  const ParsedName pn = ParseName(name);
  e.format = pn.format;
  e.name = pn.name;
  e.instrument = pn.instrument;
  e.ident = std::string(ident);
  if (e.format == "JS") {
    e.file = e.ident;
  } else {
    std::string_view p = ident;
    if (const size_t lt = p.find('<'); lt != std::string_view::npos) p = p.substr(0, lt);
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
    if (const size_t slash = p.find_last_of("/\\"); slash != std::string_view::npos) p = p.substr(slash + 1);
    e.file = std::string(p);
  }
  return e;
}

bool Matches(const FxUse& use, const proto::PluginEntry& e) {
  if (use.format != e.format || use.format.empty()) return false;
  if (use.format == "JS") return !use.file.empty() && NormalizeJs(use.file) == NormalizeJs(e.ident.empty() ? e.file : e.ident);
  if (!use.name.empty() && Lower(use.name) == Lower(e.name)) return true;
  if (use.format == "CLAP" && !use.file.empty() && use.file == e.ident) return true;
  const std::string a = FileKey(use.file), b = FileKey(e.file.empty() ? e.ident : e.file);
  return !a.empty() && a == b;
}

const proto::PluginEntry* Find(const std::vector<proto::PluginEntry>& manifest, const FxUse& use) {
  for (const auto& e : manifest)
    if (Matches(use, e)) return &e;
  return nullptr;
}

const char* Platform() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#else
  return "linux";
#endif
}

const char* Arch() {
#if defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
  return "x86";
#else
  return "unknown";
#endif
}

std::string IncompatibleReason(std::string_view format, std::string_view platform, std::string_view arch) {
  if (format == "JS") return {};
  if (platform != Platform()) return "built for " + std::string(platform) + ", this is " + Platform();
  if (arch != Arch()) return "built for " + std::string(arch) + ", REAPER here runs as " + Arch();
  return {};
}

bool Compatible(std::string_view format, std::string_view platform, std::string_view arch) {
  return IncompatibleReason(format, platform, arch).empty();
}

}  // namespace reacollab::plugins
