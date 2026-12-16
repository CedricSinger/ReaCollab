#include "core/fxfiles.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <set>

#include "core/media.h"

namespace reacollab::fxfiles {

namespace {

// ---------------------------------------------------------------------------
// Registration value
// ---------------------------------------------------------------------------

bool NeedsEscape(unsigned char c) {
  return c <= 0x20 || c == 0x7f || c == '%' || c == ';' || c == '|' || c == '"' || c == '\'' || c == '`';
}

std::string PercentEncode(std::string_view s) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  for (char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    if (NeedsEscape(c)) {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 15];
    } else {
      out += ch;
    }
  }
  return out;
}

int HexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::optional<std::string> PercentDecode(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '%') {
      out += s[i];
      continue;
    }
    if (i + 2 >= s.size()) return std::nullopt;
    const int a = HexValue(s[i + 1]), b = HexValue(s[i + 2]);
    if (a < 0 || b < 0) return std::nullopt;
    out += char(a * 16 + b);
    i += 2;
  }
  return out;
}

std::vector<std::string_view> SplitOn(std::string_view s, char sep) {
  std::vector<std::string_view> out;
  size_t pos = 0;
  for (;;) {
    const size_t e = s.find(sep, pos);
    out.push_back(s.substr(pos, e == std::string_view::npos ? std::string_view::npos : e - pos));
    if (e == std::string_view::npos) break;
    pos = e + 1;
  }
  return out;
}

std::string_view Trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

// Unquotes a chunk value (REAPER may quote it with ", ' or `).
std::string_view Unquote(std::string_view v) {
  if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'' || v.front() == '`') && v.back() == v.front())
    return v.substr(1, v.size() - 2);
  return v;
}

// ---------------------------------------------------------------------------
// Text encodings
// ---------------------------------------------------------------------------

// Length of a valid UTF-8 sequence starting at s[i] (0 if invalid).
size_t Utf8Len(std::string_view s, size_t i) {
  const auto c = static_cast<unsigned char>(s[i]);
  size_t n = 0;
  uint32_t cp = 0;
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) n = 2, cp = c & 0x1F;
  else if ((c & 0xF0) == 0xE0) n = 3, cp = c & 0x0F;
  else if ((c & 0xF8) == 0xF0) n = 4, cp = c & 0x07;
  else return 0;
  if (i + n > s.size()) return 0;
  for (size_t k = 1; k < n; ++k) {
    const auto d = static_cast<unsigned char>(s[i + k]);
    if ((d & 0xC0) != 0x80) return 0;
    cp = (cp << 6) | (d & 0x3F);
  }
  if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
      (cp >= 0xD800 && cp <= 0xDFFF))
    return 0;
  return n;
}

void AppendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out += char(cp);
  } else if (cp < 0x800) {
    out += char(0xC0 | (cp >> 6));
    out += char(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += char(0xE0 | (cp >> 12));
    out += char(0x80 | ((cp >> 6) & 0x3F));
    out += char(0x80 | (cp & 0x3F));
  } else {
    out += char(0xF0 | (cp >> 18));
    out += char(0x80 | ((cp >> 12) & 0x3F));
    out += char(0x80 | ((cp >> 6) & 0x3F));
    out += char(0x80 | (cp & 0x3F));
  }
}

std::string Utf8ToUtf16le(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size();) {
    size_t n = Utf8Len(s, i);
    uint32_t cp;
    if (n == 0) {
      cp = 0xFFFD;
      n = 1;
    } else if (n == 1) {
      cp = static_cast<unsigned char>(s[i]);
    } else {
      cp = static_cast<unsigned char>(s[i]) & (0xFF >> (n + 1));
      for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    }
    i += n;
    auto unit = [&](uint32_t u) {
      out += char(u & 0xFF);
      out += char(u >> 8);
    };
    if (cp >= 0x10000) {
      cp -= 0x10000;
      unit(0xD800 | (cp >> 10));
      unit(0xDC00 | (cp & 0x3FF));
    } else {
      unit(cp);
    }
  }
  return out;
}

bool IsTextChar(uint32_t cp) { return cp >= 0x20 ? cp != 0x7f : (cp == '\t' || cp == '\r' || cp == '\n'); }

// Whole buffer is UTF-8 text (trailing NULs allowed).
bool IsUtf8Text(std::string_view s) {
  while (!s.empty() && s.back() == '\0') s.remove_suffix(1);
  if (s.empty()) return false;
  for (size_t i = 0; i < s.size();) {
    const size_t n = Utf8Len(s, i);
    if (n == 0) return false;
    if (n == 1 && !IsTextChar(static_cast<unsigned char>(s[i]))) return false;
    i += n;
  }
  return true;
}

// Whole buffer as UTF-16LE text (optional BOM, trailing NUL units allowed) -> UTF-8.
std::optional<std::string> Utf16leText(std::string_view s, std::string& bom, size_t& trailing) {
  bom.clear();
  if (s.size() >= 2 && uint8_t(s[0]) == 0xFF && uint8_t(s[1]) == 0xFE) {
    bom = s.substr(0, 2);
    s.remove_prefix(2);
  }
  if (s.size() % 2 || s.empty()) return std::nullopt;
  trailing = 0;
  while (s.size() >= 2 && s[s.size() - 1] == '\0' && s[s.size() - 2] == '\0') {
    s.remove_suffix(2);
    trailing += 2;
  }
  if (s.empty()) return std::nullopt;
  std::string out;
  for (size_t i = 0; i < s.size(); i += 2) {
    uint32_t u = uint8_t(s[i]) | uint32_t(uint8_t(s[i + 1])) << 8;
    if (u >= 0xD800 && u <= 0xDBFF) {
      if (i + 3 >= s.size()) return std::nullopt;
      const uint32_t lo = uint8_t(s[i + 2]) | uint32_t(uint8_t(s[i + 3])) << 8;
      if (lo < 0xDC00 || lo > 0xDFFF) return std::nullopt;
      u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
      i += 2;
    } else if (u >= 0xDC00 && u <= 0xDFFF) {
      return std::nullopt;
    }
    if (!IsTextChar(u)) return std::nullopt;
    AppendUtf8(out, u);
  }
  return out;
}

// The forms a path can take in text: as is, JSON-escaped, XML-escaped.
std::vector<std::string> Forms(const std::string& p) {
  std::vector<std::string> out{p};
  std::string json, jsonSlash, xml;
  for (char c : p) {
    if (c == '\\') json += "\\\\";
    else if (c == '"') json += "\\\"";
    else json += c;
  }
  for (char c : json) {
    if (c == '/') jsonSlash += "\\/";
    else jsonSlash += c;
  }
  for (char c : p) {
    switch (c) {
      case '&': xml += "&amp;"; break;
      case '<': xml += "&lt;"; break;
      case '>': xml += "&gt;"; break;
      case '"': xml += "&quot;"; break;
      case '\'': xml += "&apos;"; break;
      default: xml += c;
    }
  }
  for (const auto& f : {json, jsonSlash, xml})
    if (std::find(out.begin(), out.end(), f) == out.end()) out.push_back(f);
  return out;
}

size_t ReplaceAll(std::string& s, const std::string& from, const std::string& to) {
  if (from.empty()) return 0;
  size_t n = 0;
  for (size_t pos = s.find(from); pos != std::string::npos; pos = s.find(from, pos + to.size())) {
    s.replace(pos, from.size(), to);
    ++n;
  }
  return n;
}

// Replaces all forms of `from` in text by the same form of `to`.
size_t ReplaceForms(std::string& text, const std::string& from, const std::string& to) {
  std::vector<std::pair<std::string, std::string>> pairs{{from, to}};
  auto kind = [](const std::string& p, int k) {
    std::string out;
    if (k == 0) {
      for (char c : p) out += c == '\\' ? std::string("\\\\") : c == '"' ? std::string("\\\"") : std::string(1, c);
    } else if (k == 1) {
      for (char c : p)
        out += c == '\\' ? std::string("\\\\") : c == '"' ? std::string("\\\"") : c == '/' ? std::string("\\/") : std::string(1, c);
    } else {
      for (char c : p)
        out += c == '&' ? std::string("&amp;") : c == '<' ? std::string("&lt;") : c == '>' ? std::string("&gt;")
             : c == '"' ? std::string("&quot;") : c == '\'' ? std::string("&apos;") : std::string(1, c);
    }
    return out;
  };
  for (int k = 0; k < 3; ++k) {
    const std::string ef = kind(from, k);
    if (ef != from) pairs.emplace_back(ef, kind(to, k));
  }
  size_t n = 0;
  for (const auto& [a, b] : pairs) n += ReplaceAll(text, a, b);
  return n;
}

bool ContainsForms(std::string_view data, const std::string& path) {
  for (const auto& f : Forms(path)) {
    if (data.find(f) != std::string_view::npos) return true;
    if (data.find(Utf8ToUtf16le(f)) != std::string_view::npos) return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Finding paths
// ---------------------------------------------------------------------------

// Runs of text (UTF-8) in binary data.
std::vector<std::string> Utf8Runs(std::string_view s) {
  std::vector<std::string> out;
  std::string cur;
  auto flush = [&] {
    if (cur.size() >= 4) out.push_back(cur);
    cur.clear();
  };
  for (size_t i = 0; i < s.size();) {
    const size_t n = Utf8Len(s, i);
    if (n == 0 || (n == 1 && static_cast<unsigned char>(s[i]) < 0x20) || (n == 1 && s[i] == 0x7f)) {
      flush();
      ++i;
      continue;
    }
    cur.append(s.substr(i, n));
    i += n;
  }
  flush();
  return out;
}

std::vector<std::string> Utf16Runs(std::string_view s) {
  std::vector<std::string> out;
  for (size_t align = 0; align < 2; ++align) {
    std::string cur;
    size_t units = 0;
    auto flush = [&] {
      if (units >= 4) out.push_back(cur);
      cur.clear();
      units = 0;
    };
    for (size_t i = align; i + 1 < s.size(); i += 2) {
      uint32_t u = uint8_t(s[i]) | uint32_t(uint8_t(s[i + 1])) << 8;
      if (u >= 0xD800 && u <= 0xDBFF && i + 3 < s.size()) {
        const uint32_t lo = uint8_t(s[i + 2]) | uint32_t(uint8_t(s[i + 3])) << 8;
        if (lo >= 0xDC00 && lo <= 0xDFFF) {
          AppendUtf8(cur, 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
          ++units;
          i += 2;
          continue;
        }
      }
      if (u < 0x20 || u == 0x7f || (u >= 0xD800 && u <= 0xDFFF) || u >= 0xFFFE) {
        flush();
        continue;
      }
      AppendUtf8(cur, u);
      ++units;
    }
    flush();
  }
  return out;
}

bool IsAlnum(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }

// Characters that end a path in surrounding text.
bool EndsPath(char c) { return c == '"' || c == '<' || c == '>' || c == '|' || c == '*' || c == '?'; }

// Where a path could be cut: before a blank or punctuation that often follows a path.
bool CutBefore(char c) { return c == ' ' || c == ',' || c == ';' || c == ')' || c == ']' || c == '&' || c == '\'' || c == '}'; }

std::string JsonUnescape(std::string s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size() && (s[i + 1] == '\\' || s[i + 1] == '/' || s[i + 1] == '"')) {
      out += s[i + 1];
      ++i;
    } else {
      out += s[i];
    }
  }
  return out;
}

std::string XmlUnescape(std::string s) {
  static const std::pair<const char*, char> kEnt[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
  std::string out;
  for (size_t i = 0; i < s.size();) {
    bool hit = false;
    if (s[i] == '&')
      for (const auto& [e, c] : kEnt)
        if (s.compare(i, std::char_traits<char>::length(e), e) == 0) {
          out += c;
          i += std::char_traits<char>::length(e);
          hit = true;
          break;
        }
    if (!hit) out += s[i++];
  }
  return out;
}

void PathsInRun(const std::string& run, const std::function<bool(const std::string&)>& exists,
                std::set<std::string>& found, size_t& budget) {
  for (size_t i = 0; i < run.size() && budget > 0; ++i) {
    const char prev = i ? run[i - 1] : ' ';
    bool start = false;
    if (i + 2 < run.size() && std::isalpha(static_cast<unsigned char>(run[i])) && run[i + 1] == ':' &&
        (run[i + 2] == '\\' || run[i + 2] == '/') && !IsAlnum(prev))
      start = true;  // C:\ or C:/
    else if (run[i] == '\\' && i + 2 < run.size() && run[i + 1] == '\\' && IsAlnum(run[i + 2]) && prev != '\\')
      start = true;  // \\server\share
    else if (run[i] == '/' && i + 1 < run.size() && (IsAlnum(run[i + 1]) || run[i + 1] == '.') && !IsAlnum(prev) &&
             prev != '<' && prev != '/' && prev != ':' && prev != '.' && prev != '\\')
      start = true;  // /Users/...
    else if (run[i] == '~' && i + 1 < run.size() && run[i + 1] == '/' && !IsAlnum(prev))
      start = true;
    else if (run[i] == '\\' && i + 2 < run.size() && run[i + 1] == '/' && IsAlnum(run[i + 2]) && !IsAlnum(prev) &&
             prev != '\\')
      start = true;  // \/Users\/... (JSON with escaped slashes)
    if (!start) continue;

    size_t end = i;
    while (end < run.size() && !EndsPath(run[end]) && end - i < 4096) ++end;
    // Longest prefix that exists, cutting before blanks/punctuation (or at the end).
    std::vector<size_t> cuts{end};
    for (size_t k = end; k > i + 2; --k)
      if (CutBefore(run[k - 1])) cuts.push_back(k - 1);
    for (size_t cut : cuts) {
      if (budget == 0) return;
      std::string cand = run.substr(i, cut - i);
      while (!cand.empty() && (cand.back() == '.' || cand.back() == ' ')) cand.pop_back();
      if (cand.size() < 4 || cand.back() == '/' || cand.back() == '\\') continue;
      bool hit = false;
      for (const auto& v : {cand, JsonUnescape(cand), XmlUnescape(cand)}) {
        --budget;
        if (exists(v)) {
          found.insert(v);
          hit = true;
          break;
        }
        if (budget == 0) return;
      }
      if (hit) {
        i = cut;
        break;
      }
    }
  }
}

}  // namespace

// ---------------------------------------------------------------------------

std::string Format(const std::vector<Entry>& entries) {
  if (entries.empty()) return {};
  std::string out = "v1";
  for (const auto& e : entries)
    out += ";" + PercentEncode(e.fx) + "|" + PercentEncode(e.hash) + "|" + PercentEncode(e.fileName) + "|" +
           PercentEncode(e.path);
  return out;
}

std::vector<Entry> Parse(std::string_view value) {
  std::vector<Entry> out;
  const auto parts = SplitOn(Unquote(Trim(value)), ';');
  if (parts.empty() || parts[0] != "v1") return out;
  for (size_t i = 1; i < parts.size(); ++i) {
    const auto f = SplitOn(parts[i], '|');
    if (f.size() != 4) continue;
    auto fx = PercentDecode(f[0]), hash = PercentDecode(f[1]), name = PercentDecode(f[2]), path = PercentDecode(f[3]);
    if (!fx || !hash || !name || !path || fx->empty() || !media::IsHash(*hash) || name->empty() || path->empty())
      continue;
    out.push_back({*fx, *hash, *name, *path});
  }
  return out;
}

std::string Attach(std::string_view state, std::string_view value) {
  std::string out;
  out.reserve(state.size() + value.size() + 16);
  // Without an existing RCFXFILES line.
  size_t pos = 0;
  while (pos < state.size()) {
    size_t nl = state.find('\n', pos);
    const size_t end = nl == std::string_view::npos ? state.size() : nl + 1;
    const std::string_view line = state.substr(pos, end - pos);
    if (Trim(line).substr(0, 10) != "RCFXFILES " && Trim(line) != "RCFXFILES") out.append(line);
    pos = end;
  }
  if (value.empty()) return out;
  const std::string line = std::string(kStateTag) + " " + std::string(value) + "\n";
  // Before the final ">" line.
  size_t last = out.size();
  while (last > 0 && (out[last - 1] == '\n' || out[last - 1] == '\r')) --last;
  const size_t lineStart = out.rfind('\n', last ? last - 1 : 0);
  const size_t start = lineStart == std::string::npos ? 0 : lineStart + 1;
  if (Trim(std::string_view(out).substr(start, last - start)) == ">") out.insert(start, line);
  else out += line;
  return out;
}

std::string Value(std::string_view state) {
  size_t pos = 0;
  while (pos < state.size()) {
    size_t nl = state.find('\n', pos);
    if (nl == std::string_view::npos) nl = state.size();
    const std::string_view line = Trim(state.substr(pos, nl - pos));
    if (line.substr(0, 10) == "RCFXFILES ") return std::string(Trim(line.substr(10)));
    pos = nl + 1;
  }
  return {};
}

std::map<std::string, std::string> Refs(std::string_view state) {
  std::map<std::string, std::string> out;
  const std::string v = Value(state);
  if (v.empty()) return out;
  for (const auto& e : Parse(v)) out.emplace(e.hash, e.fileName);
  return out;
}

std::vector<std::string> FindPaths(std::string_view data, const std::function<bool(const std::string&)>& exists) {
  std::set<std::string> found;
  size_t budget = 2000;  // existence checks
  for (const auto& run : Utf8Runs(data)) PathsInRun(run, exists, found, budget);
  for (const auto& run : Utf16Runs(data)) PathsInRun(run, exists, found, budget);
  return {found.begin(), found.end()};
}

Rewrite RewritePath(std::string_view data, const std::string& from, const std::string& to) {
  Rewrite r;
  if (from.empty()) return r;

  // JUCE binary XML at the start.
  if (data.size() >= 9 && data.substr(0, 4) == "VC2!") {
    const uint32_t size = uint8_t(data[4]) | uint32_t(uint8_t(data[5])) << 8 | uint32_t(uint8_t(data[6])) << 16 |
                          uint32_t(uint8_t(data[7])) << 24;
    if (size > 0 && size_t(size) <= data.size() - 8 && data[8 + size - 1] == '\0') {
      std::string xml(data.substr(8, size - 1));
      if (IsUtf8Text(xml)) {
        if (ReplaceForms(xml, from, to) == 0) {
          r.status = ContainsForms(data, from) ? RewriteStatus::Unsupported : RewriteStatus::NotFound;
          return r;
        }
        const uint32_t n = uint32_t(xml.size() + 1);
        r.data = "VC2!";
        for (int k = 0; k < 4; ++k) r.data += char((n >> (8 * k)) & 0xFF);
        r.data += xml;
        r.data += '\0';
        r.data.append(data.substr(8 + size));
        r.status = RewriteStatus::Ok;
        return r;
      }
    }
  }

  // UTF-8 text.
  if (IsUtf8Text(data)) {
    std::string text(data);
    r.status = ReplaceForms(text, from, to) ? RewriteStatus::Ok : RewriteStatus::NotFound;
    if (r.status == RewriteStatus::Ok) r.data = std::move(text);
    return r;
  }

  // UTF-16LE text.
  std::string bom;
  size_t trailing = 0;
  if (auto text = Utf16leText(data, bom, trailing)) {
    if (ReplaceForms(*text, from, to) == 0) return r;
    r.data = bom + Utf8ToUtf16le(*text) + std::string(trailing, '\0');
    r.status = RewriteStatus::Ok;
    return r;
  }

  r.status = ContainsForms(data, from) ? RewriteStatus::Unsupported : RewriteStatus::NotFound;
  return r;
}

bool Contains(std::string_view data, const std::string& path) { return !path.empty() && ContainsForms(data, path); }

}  // namespace reacollab::fxfiles
