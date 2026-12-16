#pragma once

// Wire protocol v1 (see docs/protocol.md). Mirrors server/internal/protocol.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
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

// One installed plugin (ARCHITECTURE.md §12.1).
struct PluginEntry {
  std::string format;  // VST, VST3, CLAP, AU, JS, LV2, DX
  std::string name;    // without the "VST3: " prefix
  std::string ident;   // REAPER's identifier (EnumInstalledFX)
  std::string file;    // file or bundle name
  std::string version;
  bool instrument = false;
  bool operator==(const PluginEntry&) const = default;
};

struct UserManifest {
  std::string userId;
  std::string platform;  // windows, macos, linux
  std::string arch;      // x86_64, arm64, x86
  std::vector<PluginEntry> plugins;
};

// An uploaded plugin package (PUT /packages/{hash}).
struct PluginPackage {
  std::string hash;
  uint64_t size = 0;
  std::string format;
  std::string name;
  std::string version;
  std::string platform;
  std::string arch;
};

// plugin.request / plugin.offer / plugin.decline / plugin.received as received.
struct PluginMessage {
  std::string requestId;
  std::string from;
  PluginEntry plugin;     // request
  PluginPackage package;  // offer
  std::string reason;     // decline
};

struct Welcome {
  std::string session;
  std::string userId;
  std::string token;
  int64_t seq = 0;
  std::vector<User> users;
  std::vector<LockInfo> locks;
  std::string serverVersion;
  std::vector<UserManifest> manifests;
};

struct LockResult {
  std::vector<ObjectRef> granted;
  std::vector<LockInfo> denied;
};

struct Error {
  std::string code;
  std::string message;
};

// One object change (state-based, see ARCHITECTURE.md §5.3).
struct Op {
  std::string opId;
  std::string kind;  // create | edit | delete | undo | redo | restore
  ObjectRef object;
  std::optional<std::string> beforeHash;
  std::optional<std::string> afterHash;
  std::optional<std::string> afterState;  // inline state (optional)
  std::vector<std::string> mediaRefs;     // hashes of the media the state references
  std::optional<std::string> revertsOpId;  // undo / redo
  int64_t seq = 0;                        // assigned by the server
};

inline constexpr size_t kMaxLabel = 256;  // bytes

struct Transaction {
  std::string txId;
  std::string author;
  std::string ts;     // RFC 3339, from the server
  std::string label;  // e.g. REAPER's undo description; may be empty
  std::vector<Op> ops;
};

struct OpAck {
  std::string txId;
  std::string ts;
  std::vector<int64_t> seqs;
};

struct Conflict {
  ObjectRef object;
  std::string holder;                      // reason "lock"
  std::optional<std::string> currentHash;  // reason "stale_before_hash"
};

struct OpReject {
  std::string txId;
  std::string reason;  // lock | stale_before_hash | missing_state | missing_media | invalid
  std::string message;
  std::vector<Conflict> conflicts;
  std::vector<std::string> missing;
};

struct SnapshotObject {
  ObjectRef object;
  std::string hash;
  int64_t seq = 0;
};

struct Snapshot {
  int64_t seq = 0;
  std::vector<SnapshotObject> objects;
};

struct SyncOps {
  int64_t seq = 0;
  std::vector<Transaction> transactions;
};

// history.result: transactions in increasing seq; `more`: older ones exist.
struct HistoryPage {
  std::vector<Transaction> transactions;
  bool more = false;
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
std::string MakeOpSubmit(const std::string& id, const std::string& txId, const std::vector<Op>& ops,
                         const std::string& label = {});
std::string MakeSyncSince(const std::string& id, int64_t lastSeq);
std::string MakeHistoryRequest(const std::string& id, int64_t beforeSeq, int limit);  // beforeSeq 0: newest
std::string MakeStateRequest(const std::string& id, int64_t seq);
std::string MakePluginManifest(const std::string& id, const UserManifest& m);
std::string MakePluginRequest(const std::string& id, const std::string& requestId, const std::string& to,
                              const PluginEntry& plugin);
std::string MakePluginOffer(const std::string& id, const std::string& requestId, const PluginPackage& p);
std::string MakePluginDecline(const std::string& id, const std::string& requestId, const std::string& reason);
std::string MakePluginReceived(const std::string& id, const std::string& requestId);

// Deserializers (throw nlohmann::json::exception on malformed input).
Welcome ParseWelcome(const json& j);
LockResult ParseLockResult(const json& j);
std::vector<LockInfo> ParseLockChanged(const json& j);
User ParseUserEvent(const json& j);
std::pair<std::string, Presence> ParsePresence(const json& j);  // user id, presence
Error ParseError(const json& j);
Transaction ParseTransaction(const json& j);  // op.broadcast, or an entry of sync.ops
OpAck ParseOpAck(const json& j);
OpReject ParseOpReject(const json& j);
Snapshot ParseSnapshot(const json& j);
SyncOps ParseSyncOps(const json& j);
HistoryPage ParseHistoryResult(const json& j);
Snapshot ParseStateResult(const json& j);  // same shape as a snapshot
UserManifest ParsePluginManifest(const json& j);
PluginMessage ParsePluginMessage(const json& j);

// Shortens a label to kMaxLabel bytes without cutting a UTF-8 sequence.
std::string TruncateLabel(std::string label);

// Random UUID v4 for tx_id / op_id.
std::string NewUuid();

// JSON strings must be valid UTF-8; other states travel as blobs.
bool IsValidUtf8(std::string_view s);

}  // namespace reacollab::proto
