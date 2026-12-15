#pragma once

#include <string>
#include <string_view>

namespace reacollab {

// Lowercase hex SHA-256 of the bytes (the hash format the server uses for states and blobs).
std::string Sha256Hex(std::string_view data);

}  // namespace reacollab
