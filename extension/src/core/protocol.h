#pragma once

// Wire protocol v1 (see docs/protocol.md). Mirrors server/internal/protocol.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace reacollab::proto {

using json = nlohmann::json;

inline constexpr int kVersion = 1;

struct ObjectRef {
  std::string type;
  std::string id;

  std::string Key() const { return type + ":" + id; }
  bool operator==(const ObjectRef&) const = default;
  bool operator<(const ObjectRef& o) const { return Key() < o.Key(); }

  static ObjectRef Track(const std::string& guid) { return {"track", guid}; }
};

struct Presence {
  std::string playState;  // stopped|playing|paused|recording
  double cursor = 0;
  std::vector<std::string> selectedTracks;

  bool operator==(const Presence&) const = default;
};

struct User {
  std::string id;
  std::string name;
  std::string color;  // "#rrggbb"
  bool online = false;
  std::optional<Presence> presence;
};

struct LockInfo {
  ObjectRef object;
  std::string holder;  // "" = released
};

struct Hello {
  std::string session;
  std::string password;
  std::string token;
  std::string userName;
  std::string color;
  std::string clientVersion;
  std::string reaperVersion;
  bool create = false;
  std::string createPassword;
};

struct Welcome {
  std::string session;
  std::string userId;
  std::string token;
  int64_t seq = 0;
  std::vector<User> users;
  std::vector<LockInfo> locks;
  std::string serverVersion;
};

struct LockResult {
  std::vector<ObjectRef> granted;
  std::vector<LockInfo> denied;
};

struct Error {
  std::string code;
  std::string message;
};

// Parsed envelope of an incoming message. `body` holds the full message.
struct Incoming {
  std::string type;
  std::string id;
  int v = 0;
  json body;
};

// Parses a message; returns nullopt for malformed JSON or a missing type.
std::optional<Incoming> Parse(const std::string& text);

// Serializers for outgoing messages.
std::string MakeHello(const std::string& id, const Hello& h);
std::string MakePing(const std::string& id);
std::string MakeLockRequest(const std::string& id, const std::vector<ObjectRef>& objs,
                            int64_t ttlMs = 0, bool atomic = false);
std::string MakeLockRelease(const std::string& id, const std::vector<ObjectRef>& objs);
std::string MakePresence(const Presence& p);

// Deserializers (throw nlohmann::json::exception on malformed input).
Welcome ParseWelcome(const json& j);
LockResult ParseLockResult(const json& j);
std::vector<LockInfo> ParseLockChanged(const json& j);
User ParseUserEvent(const json& j);
std::pair<std::string, Presence> ParsePresence(const json& j);  // user id, presence
Error ParseError(const json& j);

}  // namespace reacollab::proto
