#include "core/protocol.h"

namespace reacollab::proto {

namespace {

json Envelope(const char* type, const std::string& id) {
  json j{{"type", type}, {"v", kVersion}};
  if (!id.empty()) j["id"] = id;
  return j;
}

json RefJson(const ObjectRef& o) { return json{{"type", o.type}, {"id", o.id}}; }

ObjectRef RefFrom(const json& j) {
  return ObjectRef{j.at("type").get<std::string>(), j.at("id").get<std::string>()};
}

std::string Str(const json& j, const char* key) {
  auto it = j.find(key);
  return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

Presence PresenceFrom(const json& j) {
  Presence p;
  p.playState = Str(j, "play_state");
  if (auto it = j.find("cursor"); it != j.end() && it->is_number()) p.cursor = it->get<double>();
  if (auto it = j.find("selected_tracks"); it != j.end() && it->is_array())
    p.selectedTracks = it->get<std::vector<std::string>>();
  return p;
}

User UserFrom(const json& j) {
  User u;
  u.id = j.at("id").get<std::string>();
  u.name = Str(j, "name");
  u.color = Str(j, "color");
  u.online = j.value("online", false);
  if (auto it = j.find("presence"); it != j.end() && it->is_object()) u.presence = PresenceFrom(*it);
  return u;
}

LockInfo LockFrom(const json& j) { return LockInfo{RefFrom(j.at("object")), Str(j, "holder")}; }

template <typename T, typename F>
std::vector<T> ListFrom(const json& j, const char* key, F f) {
  std::vector<T> out;
  if (auto it = j.find(key); it != j.end() && it->is_array())
    for (const auto& e : *it) out.push_back(f(e));
  return out;
}

json RefsJson(const std::vector<ObjectRef>& objs) {
  json arr = json::array();
  for (const auto& o : objs) arr.push_back(RefJson(o));
  return arr;
}

}  // namespace

std::optional<Incoming> Parse(const std::string& text) {
  json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded() || !j.is_object()) return std::nullopt;
  Incoming in;
  in.type = Str(j, "type");
  if (in.type.empty()) return std::nullopt;
  in.id = Str(j, "id");
  in.v = j.value("v", 0);
  in.body = std::move(j);
  return in;
}

std::string MakeHello(const std::string& id, const Hello& h) {
  json j = Envelope("hello", id);
  j["session"] = h.session;
  j["user_name"] = h.userName;
  if (!h.token.empty()) j["token"] = h.token;
  if (!h.password.empty()) j["password"] = h.password;
  if (!h.color.empty()) j["color"] = h.color;
  if (!h.clientVersion.empty()) j["client_version"] = h.clientVersion;
  if (!h.reaperVersion.empty()) j["reaper_version"] = h.reaperVersion;
  if (h.create) j["create"] = true;
  if (!h.createPassword.empty()) j["create_password"] = h.createPassword;
  return j.dump();
}

std::string MakePing(const std::string& id) { return Envelope("ping", id).dump(); }

std::string MakeLockRequest(const std::string& id, const std::vector<ObjectRef>& objs,
                            int64_t ttlMs, bool atomic) {
  json j = Envelope("lock.request", id);
  j["objects"] = RefsJson(objs);
  if (ttlMs > 0) j["ttl_ms"] = ttlMs;
  if (atomic) j["atomic"] = true;
  return j.dump();
}

std::string MakeLockRelease(const std::string& id, const std::vector<ObjectRef>& objs) {
  json j = Envelope("lock.release", id);
  j["objects"] = RefsJson(objs);
  return j.dump();
}

std::string MakePresence(const Presence& p) {
  json j = Envelope("presence", "");
  j["play_state"] = p.playState;
  j["cursor"] = p.cursor;
  j["selected_tracks"] = p.selectedTracks;
  return j.dump();
}

Welcome ParseWelcome(const json& j) {
  Welcome w;
  w.session = Str(j, "session");
  w.userId = j.at("user_id").get<std::string>();
  w.token = Str(j, "token");
  w.seq = j.value("seq", int64_t{0});
  w.users = ListFrom<User>(j, "users", UserFrom);
  w.locks = ListFrom<LockInfo>(j, "locks", LockFrom);
  w.serverVersion = Str(j, "server_version");
  return w;
}

LockResult ParseLockResult(const json& j) {
  return LockResult{ListFrom<ObjectRef>(j, "granted", RefFrom), ListFrom<LockInfo>(j, "denied", LockFrom)};
}

std::vector<LockInfo> ParseLockChanged(const json& j) { return ListFrom<LockInfo>(j, "changes", LockFrom); }

User ParseUserEvent(const json& j) { return UserFrom(j.at("user")); }

std::pair<std::string, Presence> ParsePresence(const json& j) {
  return {Str(j, "user_id"), PresenceFrom(j)};
}

Error ParseError(const json& j) { return Error{Str(j, "code"), Str(j, "message")}; }

}  // namespace reacollab::proto
