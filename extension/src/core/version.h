#pragma once

#include <string_view>

namespace reacollab {

// Extension version, e.g. "0.1.0".
std::string_view Version();

// Protocol version spoken on the wire (see docs/protocol.md).
inline constexpr int kProtocolVersion = 1;

}  // namespace reacollab
