#pragma once

// UTF-8 paths for std::filesystem. REAPER's chunks and API use UTF-8; on Windows a plain
// std::string would be read in the ANSI code page.

#include <filesystem>
#include <string>

namespace reacollab::net {

inline std::filesystem::path P(const std::string& utf8) {
#ifdef _WIN32
  return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
#else
  return std::filesystem::path(utf8);
#endif
}

inline std::string U8(const std::filesystem::path& p) {
#ifdef _WIN32
  const auto u = p.u8string();
  return std::string(u.begin(), u.end());
#else
  return p.string();
#endif
}

// '/'-separated relative path (generic form, UTF-8).
inline std::string Generic(const std::filesystem::path& p) {
  const auto u = p.generic_u8string();
  return std::string(u.begin(), u.end());
}

}  // namespace reacollab::net
