#pragma once

// Media references in sync states (ARCHITECTURE.md §5.2, §11).
//
// A media file is identified by the SHA-256 of its content. In a sync state its path
// (`FILE "..."` in a `<SOURCE` block) is replaced by the portable reference
// `media/<sha256>/<file name>`; each machine maps that back to a local file.

#include <optional>
#include <string>
#include <string_view>

namespace reacollab::media {

struct Ref {
  std::string hash;      // lowercase hex SHA-256
  std::string fileName;  // original file name, for the local copy and for people

  bool operator==(const Ref&) const = default;
};

std::string FormatRef(const Ref& r);
std::optional<Ref> ParseRef(std::string_view s);

bool IsHash(std::string_view s);

// Last path component; both '/' and '\' separate.
std::string BaseName(std::string_view path);

// A file or folder name that is valid on Windows, macOS and Linux: no separators or
// reserved characters, no trailing dots/blanks, no reserved device names, not empty.
std::string SafeName(std::string_view name);

// Recognizes a downloaded copy, ".../media/<sha256>/<file name>": its hash is its folder
// name, so it needs no hashing (and works while the download is still running).
std::optional<Ref> RefFromDownloadPath(std::string_view path);

}  // namespace reacollab::media
