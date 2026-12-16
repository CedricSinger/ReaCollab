#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace reacollab {

// Lowercase hex SHA-256 of the bytes (the hash format the server uses for states and blobs).
std::string Sha256Hex(std::string_view data);

// Incremental SHA-256, e.g. for files read in pieces.
class Sha256 {
 public:
  Sha256();
  void Update(std::string_view data);
  void Update(const void* data, size_t size) { Update(std::string_view(static_cast<const char*>(data), size)); }
  std::string FinalHex();  // the object is reset afterwards

 private:
  std::array<uint32_t, 8> h_;
  std::array<uint8_t, 64> buf_;
  size_t bufLen_ = 0;
  uint64_t total_ = 0;
};

}  // namespace reacollab
