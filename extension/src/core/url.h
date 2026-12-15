#pragma once

#include <optional>
#include <string>

namespace reacollab {

struct ServerUrl {
  std::string ws;    // e.g. ws://host:8740/ws
  std::string http;  // e.g. http://host:8740   (for /blobs)
};

// Normalizes what a user types into the server field:
//   "host"              -> ws://host:8740/ws
//   "host:9000"         -> ws://host:9000/ws
//   "ws://host:9000"    -> ws://host:9000/ws
//   "https://example.com" -> wss://example.com/ws
// Returns nullopt for empty input or unsupported schemes.
std::optional<ServerUrl> NormalizeServerUrl(const std::string& input);

}  // namespace reacollab
