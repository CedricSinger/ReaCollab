#include "core/protocol.h"

#include <cstdio>
#include <random>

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

std::optional<std::string> OptStr(const json& j, const char* key) {
  auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return std::nullopt;
  return it->get<std::string>();
}

json OptJson(const std::optional<std::string>& s) { return s ? json(*s) : json(nullptr); }

Op OpFrom(const json& j) {
  Op op;
  op.opId = Str(j, "op_id");
  op.kind = Str(j, "kind");
  op.object = ObjectRef{Str(j, "object_type"), Str(j, "object_id")};
  op.beforeHash = OptStr(j, "before_hash");
  op.afterHash = OptStr(j, "after_hash");
  op.afterState = OptStr(j, "after_state");
  if (auto it = j.find("media_refs"); it != j.end() && it->is_array())
    for (const auto& h : *it)
      if (h.is_string()) op.mediaRefs.push_back(h.get<std::string>());
  op.revertsOpId = OptStr(j, "reverts_op_id");
  op.seq = j.value("seq", int64_t{0});
  return op;
}

PluginEntry PluginEntryFrom(const json& j) {
  PluginEntry e;
  e.format = Str(j, "format");
  e.name = Str(j, "name");
  e.ident = Str(j, "ident");
  e.file = Str(j, "file");
  e.version = Str(j, "version");
  if (auto it = j.find("instrument"); it != j.end() && it->is_boolean()) e.instrument = it->get<bool>();
  return e;
}

json PluginEntryJson(const PluginEntry& e) {
  json j{{"format", e.format}, {"name", e.name}};
  if (!e.ident.empty()) j["ident"] = e.ident;
  if (!e.file.empty()) j["file"] = e.file;
  if (!e.version.empty()) j["version"] = e.version;
  if (e.instrument) j["instrument"] = true;
  return j;
}

UserManifest ManifestFrom(const json& j) {
  UserManifest m;
  m.userId = Str(j, "user_id");
  m.platform = Str(j, "platform");
  m.arch = Str(j, "arch");
  m.plugins = ListFrom<PluginEntry>(j, "plugins", PluginEntryFrom);
  return m;
}

// Plugin names and paths come from REAPER and the file system: replace what is not valid
// UTF-8 instead of throwing.
std::string Dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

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

std::string MakeOpSubmit(const std::string& id, const std::string& txId, const std::vector<Op>& ops,
                         const std::string& label) {
  json j = Envelope("op.submit", id);
  j["tx_id"] = txId;
  if (!label.empty()) j["label"] = label;
  json arr = json::array();
  for (const auto& op : ops) {
    json o{{"op_id", op.opId},           {"kind", op.kind},
           {"object_type", op.object.type}, {"object_id", op.object.id},
           {"before_hash", OptJson(op.beforeHash)}, {"after_hash", OptJson(op.afterHash)}};
    if (op.afterState) o["after_state"] = *op.afterState;
    if (!op.mediaRefs.empty()) o["media_refs"] = op.mediaRefs;
    if (op.revertsOpId) o["reverts_op_id"] = *op.revertsOpId;
    arr.push_back(std::move(o));
  }
  j["ops"] = std::move(arr);
  return j.dump();
}

std::string MakeSyncSince(const std::string& id, int64_t lastSeq) {
  json j = Envelope("sync.since", id);
  j["last_seq"] = lastSeq;
  return j.dump();
}

std::string MakeHistoryRequest(const std::string& id, int64_t beforeSeq, int limit) {
  json j = Envelope("history.request", id);
  j["before_seq"] = beforeSeq;
  j["limit"] = limit;
  return j.dump();
}

std::string MakeStateRequest(const std::string& id, int64_t seq) {
  json j = Envelope("state.request", id);
  j["seq"] = seq;
  return j.dump();
}

std::string MakePluginManifest(const std::string& id, const UserManifest& m) {
  json j = Envelope("plugin.manifest", id);
  j["platform"] = m.platform;
  j["arch"] = m.arch;
  json arr = json::array();
  for (const auto& e : m.plugins) arr.push_back(PluginEntryJson(e));
  j["plugins"] = std::move(arr);
  return Dump(j);
}

std::string MakePluginRequest(const std::string& id, const std::string& requestId, const std::string& to,
                              const PluginEntry& plugin) {
  json j = Envelope("plugin.request", id);
  j["request_id"] = requestId;
  j["to"] = to;
  j["plugin"] = PluginEntryJson(plugin);
  return Dump(j);
}

std::string MakePluginOffer(const std::string& id, const std::string& requestId, const PluginPackage& p) {
  json j = Envelope("plugin.offer", id);
  j["request_id"] = requestId;
  json pkg{{"hash", p.hash},   {"size", p.size},         {"format", p.format},
           {"name", p.name},   {"platform", p.platform}, {"arch", p.arch}};
  if (!p.version.empty()) pkg["version"] = p.version;
  j["package"] = std::move(pkg);
  return Dump(j);
}

std::string MakePluginDecline(const std::string& id, const std::string& requestId, const std::string& reason) {
  json j = Envelope("plugin.decline", id);
  j["request_id"] = requestId;
  if (!reason.empty()) j["reason"] = reason;
  return Dump(j);
}

std::string MakePluginReceived(const std::string& id, const std::string& requestId) {
  json j = Envelope("plugin.received", id);
  j["request_id"] = requestId;
  return Dump(j);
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
  w.manifests = ListFrom<UserManifest>(j, "manifests", ManifestFrom);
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

Transaction ParseTransaction(const json& j) {
  Transaction t;
  t.txId = Str(j, "tx_id");
  t.author = Str(j, "author");
  t.ts = Str(j, "ts");
  t.label = Str(j, "label");
  t.ops = ListFrom<Op>(j, "ops", OpFrom);
  return t;
}

OpAck ParseOpAck(const json& j) {
  OpAck a;
  a.txId = Str(j, "tx_id");
  a.ts = Str(j, "ts");
  if (auto it = j.find("seqs"); it != j.end() && it->is_array()) a.seqs = it->get<std::vector<int64_t>>();
  return a;
}

OpReject ParseOpReject(const json& j) {
  OpReject r;
  r.txId = Str(j, "tx_id");
  r.reason = Str(j, "reason");
  r.message = Str(j, "message");
  r.conflicts = ListFrom<Conflict>(j, "conflicts", [](const json& c) {
    return Conflict{RefFrom(c.at("object")), Str(c, "holder"), OptStr(c, "current_hash")};
  });
  if (auto it = j.find("missing"); it != j.end() && it->is_array())
    r.missing = it->get<std::vector<std::string>>();
  return r;
}

Snapshot ParseSnapshot(const json& j) {
  Snapshot s;
  s.seq = j.value("seq", int64_t{0});
  s.objects = ListFrom<SnapshotObject>(j, "objects", [](const json& o) {
    return SnapshotObject{RefFrom(o.at("object")), Str(o, "hash"), o.value("seq", int64_t{0})};
  });
  return s;
}

SyncOps ParseSyncOps(const json& j) {
  SyncOps s;
  s.seq = j.value("seq", int64_t{0});
  s.transactions = ListFrom<Transaction>(j, "transactions", ParseTransaction);
  return s;
}

HistoryPage ParseHistoryResult(const json& j) {
  HistoryPage p;
  p.transactions = ListFrom<Transaction>(j, "transactions", ParseTransaction);
  p.more = j.value("more", false);
  return p;
}

Snapshot ParseStateResult(const json& j) { return ParseSnapshot(j); }

UserManifest ParsePluginManifest(const json& j) { return ManifestFrom(j); }

PluginMessage ParsePluginMessage(const json& j) {
  PluginMessage m;
  m.requestId = Str(j, "request_id");
  m.from = Str(j, "from");
  m.reason = Str(j, "reason");
  if (auto it = j.find("plugin"); it != j.end() && it->is_object()) m.plugin = PluginEntryFrom(*it);
  if (auto it = j.find("package"); it != j.end() && it->is_object()) {
    const json& p = *it;
    m.package.hash = Str(p, "hash");
    if (auto s = p.find("size"); s != p.end() && s->is_number_unsigned()) m.package.size = s->get<uint64_t>();
    m.package.format = Str(p, "format");
    m.package.name = Str(p, "name");
    m.package.version = Str(p, "version");
    m.package.platform = Str(p, "platform");
    m.package.arch = Str(p, "arch");
  }
  return m;
}

std::string TruncateLabel(std::string label) {
  if (label.size() <= kMaxLabel) return label;
  size_t n = kMaxLabel;
  while (n > 0 && (static_cast<unsigned char>(label[n]) & 0xc0) == 0x80) --n;  // continuation byte
  label.resize(n);
  return label;
}

std::string NewUuid() {
  static thread_local std::mt19937_64 rng{std::random_device{}() ^
                                          (uint64_t(std::random_device{}()) << 32)};
  uint64_t a = rng(), b = rng();
  a = (a & 0xffffffffffff0fffULL) | 0x0000000000004000ULL;  // version 4
  b = (b & 0x3fffffffffffffffULL) | 0x8000000000000000ULL;  // variant 10
  char buf[40];
  std::snprintf(buf, sizeof buf, "%08x-%04x-%04x-%04x-%012llx", unsigned(a >> 32),
                unsigned((a >> 16) & 0xffff), unsigned(a & 0xffff), unsigned(b >> 48),
                (unsigned long long)(b & 0xffffffffffffULL));
  return buf;
}

bool IsValidUtf8(std::string_view s) {
  size_t i = 0;
  while (i < s.size()) {
    const auto c = static_cast<unsigned char>(s[i]);
    size_t n = 0;
    uint32_t cp = 0;
    if (c < 0x80) {
      ++i;
      continue;
    } else if ((c & 0xe0) == 0xc0) {
      n = 1;
      cp = c & 0x1f;
    } else if ((c & 0xf0) == 0xe0) {
      n = 2;
      cp = c & 0x0f;
    } else if ((c & 0xf8) == 0xf0) {
      n = 3;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + n >= s.size()) return false;  // truncated sequence
    for (size_t k = 1; k <= n; ++k) {
      const auto cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xc0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3f);
    }
    // Overlong forms, surrogates and values above U+10FFFF are invalid.
    if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || cp > 0x10ffff ||
        (cp >= 0xd800 && cp <= 0xdfff))
      return false;
    i += n + 1;
  }
  return true;
}

}  // namespace reacollab::proto
