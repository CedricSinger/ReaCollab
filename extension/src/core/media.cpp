#include "core/media.h"

#include <algorithm>
#include <cctype>

namespace reacollab::media {

namespace {

constexpr std::string_view kPrefix = "media/";

}  // namespace

bool IsHash(std::string_view s) {
  return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

std::string FormatRef(const Ref& r) { return std::string(kPrefix) + r.hash + "/" + r.fileName; }

std::optional<Ref> ParseRef(std::string_view s) {
  if (s.substr(0, kPrefix.size()) != kPrefix) return std::nullopt;
  s.remove_prefix(kPrefix.size());
  if (s.size() < 66 || s[64] != '/' || !IsHash(s.substr(0, 64))) return std::nullopt;
  Ref r{std::string(s.substr(0, 64)), std::string(s.substr(65))};
  if (r.fileName.empty() || r.fileName.find_first_of("/\\") != std::string::npos) return std::nullopt;
  return r;
}

std::string BaseName(std::string_view path) {
  const size_t slash = path.find_last_of("/\\");
  return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

std::string SafeName(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (char c : name) {
    const auto u = static_cast<unsigned char>(c);
    out.push_back(u < 32 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos ? '_' : c);
  }
  while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
  while (!out.empty() && out.front() == ' ') out.erase(out.begin());
  if (out.empty() || out == "." || out == "..") return "_";
  // Windows device names, also with an extension ("CON.wav").
  std::string stem = out.substr(0, out.find('.'));
  std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return char(std::toupper(c)); });
  static const char* kReserved[] = {"CON",  "PRN",  "AUX",  "NUL",  "COM1", "COM2", "COM3", "COM4",
                                    "COM5", "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3",
                                    "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
  for (const char* r : kReserved)
    if (stem == r) return "_" + out;
  return out;
}

std::optional<Ref> RefFromDownloadPath(std::string_view path) {
  const size_t s2 = path.find_last_of("/\\");
  if (s2 == std::string_view::npos || s2 < 65) return std::nullopt;
  const size_t s1 = s2 - 65;
  if (path[s1] != '/' && path[s1] != '\\') return std::nullopt;
  const std::string_view hash = path.substr(s1 + 1, 64);
  if (!IsHash(hash)) return std::nullopt;
  if (s1 < 5 || path.substr(s1 - 5, 5) != "media") return std::nullopt;
  if (s1 > 5 && path[s1 - 6] != '/' && path[s1 - 6] != '\\') return std::nullopt;
  std::string name(path.substr(s2 + 1));
  if (name.empty()) return std::nullopt;
  return Ref{std::string(hash), std::move(name)};
}

}  // namespace reacollab::media
