#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace reacollab::base64 {

std::string Encode(std::string_view data);
// Standard alphabet with padding; whitespace is skipped. nullopt for anything else.
std::optional<std::string> Decode(std::string_view text);

}  // namespace reacollab::base64
