#pragma once

// Minimal ZIP archives for plugin packages (ARCHITECTURE.md §12.3): deflate or stored entries,
// UTF-8 names, Unix modes (executable bits, symlinks inside macOS bundles). No ZIP64: an
// archive and each entry stay below 4 GiB. Paths are UTF-8.

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace reacollab::net::zip {

inline constexpr uint64_t kMaxArchive = 0xFFFFFFFFull - 1;

class Writer {
 public:
  bool Open(const std::string& path);
  // Adds a file's content (deflated); mode: Unix permission bits.
  bool AddFile(const std::string& name, const std::string& srcPath, uint32_t mode = 0644);
  bool AddData(const std::string& name, const std::string& data, uint32_t mode = 0644);
  bool AddDir(const std::string& name, uint32_t mode = 0755);  // name ends with '/'
  bool AddSymlink(const std::string& name, const std::string& target);
  // Adds a file or a folder (recursively, symlinks kept as links) under `name`. Stops with an
  // error once the content exceeds `limit` bytes.
  bool AddTree(const std::string& srcPath, const std::string& name, uint64_t limit);
  bool Close();  // writes the central directory

  const std::string& Error() const { return error_; }
  uint64_t ContentBytes() const { return content_; }

 private:
  struct Central {
    std::string name;
    uint16_t method = 0;
    uint32_t crc = 0;
    uint32_t csize = 0, usize = 0;
    uint32_t external = 0;
    uint32_t offset = 0;
  };
  bool Fail(std::string why);
  bool WriteEntry(const std::string& name, uint32_t external, bool deflate, std::istream* in, const std::string* data);

  std::ofstream out_;
  std::vector<Central> entries_;
  uint64_t content_ = 0;
  std::string error_;
};

struct Entry {
  std::string name;
  uint16_t method = 0;
  uint32_t crc = 0;
  uint64_t csize = 0, usize = 0;
  uint32_t mode = 0;  // Unix mode (type and permissions), 0 if the archive has none
  uint64_t offset = 0;  // of the local header
  bool IsDir() const;
  bool IsSymlink() const;
};

class Reader {
 public:
  bool Open(const std::string& path);
  const std::vector<Entry>& Entries() const { return entries_; }
  // Small entries (package description, symlink targets).
  bool ReadData(const Entry& e, std::string& out, uint64_t limit = 1u << 20);
  // Writes the entry's content to a file (created or replaced), checking the CRC.
  bool ExtractFile(const Entry& e, const std::string& dest);
  const std::string& Error() const { return error_; }

 private:
  bool Fail(std::string why);
  template <typename Sink>
  bool Inflate(const Entry& e, Sink sink);

  std::ifstream in_;
  uint64_t fileSize_ = 0;
  std::vector<Entry> entries_;
  std::string error_;
};

// An entry name that is safe to extract: relative, '/'-separated, no "." or ".." components,
// no backslashes, drive letters or control characters.
bool SafeEntryName(const std::string& name);

}  // namespace reacollab::net::zip
