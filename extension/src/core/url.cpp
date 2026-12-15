#include "core/url.h"

#include <algorithm>
#include <cctype>

namespace reacollab {

namespace {

constexpr const char* kDefaultPort = "8740";

std::string Trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}

}  // namespace

std::optional<ServerUrl> NormalizeServerUrl(const std::string& input) {
  std::string s = Trim(input);
  if (s.empty()) return std::nullopt;

  bool secure = false;
  bool explicitScheme = false;
  if (auto pos = s.find("://"); pos != std::string::npos) {
    const std::string scheme = Lower(s.substr(0, pos));
    if (scheme == "ws" || scheme == "http") {
      secure = false;
    } else if (scheme == "wss" || scheme == "https") {
      secure = true;
    } else {
      return std::nullopt;
    }
    explicitScheme = true;
    s = s.substr(pos + 3);
  }

  std::string hostPort = s;
  if (auto slash = s.find('/'); slash != std::string::npos) hostPort = s.substr(0, slash);
  if (hostPort.empty()) return std::nullopt;

  // Add the default port unless one is given (IPv6 literals: "[::1]:8740").
  const bool bracketed = hostPort.front() == '[';
  const auto closing = hostPort.find(']');
  const bool hasPort = bracketed ? (closing != std::string::npos && closing + 1 < hostPort.size() &&
                                    hostPort[closing + 1] == ':')
                                 : hostPort.find(':') != std::string::npos;
  // Behind a TLS reverse proxy the standard port is the sensible default.
  if (!hasPort && !(explicitScheme && secure)) hostPort += std::string(":") + kDefaultPort;

  ServerUrl out;
  out.ws = std::string(secure ? "wss://" : "ws://") + hostPort + "/ws";
  out.http = std::string(secure ? "https://" : "http://") + hostPort;
  return out;
}

}  // namespace reacollab
