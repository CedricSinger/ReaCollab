#pragma once

// Client side of a collaboration session, independent of REAPER and of the
// network library: the owner feeds transport events and the current track
// selection in, and calls Tick() regularly. Everything runs on one thread
// (REAPER's main thread).

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/protocol.h"

namespace reacollab {

// Abstract WebSocket. Open() is asynchronous: the owner later calls
// SessionClient::OnOpen / OnMessage / OnClosed for that connection. After
// Close() no further events of the closed connection may be delivered.
class Transport {
 public:
  virtual ~Transport() = default;
  virtual void Open(const std::string& url) = 0;
  virtual void Close() = 0;
  virtual void Send(const std::string& text) = 0;
  // Message the transport may send on its own while the caller's thread is busy (e.g. REAPER
  // shows a modal dialog or renders), so the server does not drop the session. Set once the
  // session is up; Open() and Close() switch it off again.
  virtual void SetKeepAlive(const std::string& /*text*/) {}
};

struct ConnectParams {
  std::string url;  // normalized ws:// URL
  std::string session;
  std::string userName;
  std::string password;
  std::string color;
  bool create = false;
  std::string createPassword;
  std::string clientVersion;
  std::string reaperVersion;
};

enum class ConnState {
  Disconnected,  // idle, or the user disconnected
  Connecting,    // transport opening or hello sent, waiting for welcome
  Connected,
  Reconnecting,  // connection lost, waiting for the next attempt
  Failed,        // the server refused us (e.g. wrong password); no retry
};

const char* ToString(ConnState s);

struct Notice {
  double time = 0;
  proto::ObjectRef object;  // empty type for general notices
  std::string holderName;   // lock denials: who holds it
  std::string text;
};

// Receives session events (the sync engine). All calls happen on the client's thread.
class SessionListener {
 public:
  virtual ~SessionListener() = default;
  virtual void OnSessionStarted() {}  // welcome received (first connect and every reconnect)
  virtual void OnConnectionLost() {}  // reconnecting; session state is kept
  virtual void OnSessionEnded() {}    // Disconnect() or Connect() to something else
  // op.ack, op.reject, op.broadcast, sync.ops, sync.snapshot, history.result, state.result,
  // plugin.* and error responses.
  virtual void OnSessionMessage(const proto::Incoming& in) { (void)in; }
  virtual void OnLocksChanged() {}  // lock.result or lock.changed processed
};

class SessionClient {
 public:
  using Clock = std::function<double()>;  // monotonic seconds

  struct Timing {
    double pingInterval = 5;
    double serverTimeout = 15;     // no message from the server for this long -> reconnect
    double handshakeTimeout = 15;
    double releaseGrace = 2;       // keep a lock this long after deselecting
    double presenceInterval = 0.25;
    double reconnectMin = 1;
    double reconnectMax = 30;
  };

  SessionClient(Transport& transport, Clock clock);
  SessionClient(Transport& transport, Clock clock, Timing timing);

  void Connect(const ConnectParams& params);
  void Disconnect();

  // Transport events.
  void OnOpen();
  void OnMessage(const std::string& text);
  void OnClosed(const std::string& reason);

  // Periodic work: heartbeat, timeouts, reconnect, delayed lock release, presence.
  void Tick();

  // Inputs from REAPER.
  void SetSelectedTracks(const std::vector<std::string>& guids);
  void SetPresence(const proto::Presence& p);

  // Replaces all listeners by `l`; AddListener adds one (called in the order added).
  void SetListener(SessionListener* l) { listeners_ = {l}; }
  void AddListener(SessionListener* l) { listeners_.push_back(l); }

  // For the sync engine.
  // Requests locks; quiet: no "locked by" notice for denials; atomic: all or none.
  // Returns the request id.
  std::string RequestLocks(const std::vector<proto::ObjectRef>& objs, int64_t ttlMs, bool quiet,
                           bool atomic = false);
  // A lock that is about to be released (not selected) is kept for another grace period.
  void KeepLock(const proto::ObjectRef& o);
  std::string NextRequestId() { return NextId(); }
  void SendText(const std::string& text) { Send(text); }
  void AddNotice(Notice n);
  bool IsHost() const { return params_.create; }
  // Identifies the session across reconnects (server URL, session, user).
  std::string SessionKey() const { return params_.url + "|" + params_.session + "|" + userId_; }

  // State.
  ConnState State() const { return state_; }
  const std::string& Status() const { return status_; }
  const std::string& UserId() const { return userId_; }
  const std::string& Session() const { return params_.session; }
  const std::string& ServerVersion() const { return serverVersion_; }
  const std::string& Token() const { return token_; }
  int64_t Seq() const { return seq_; }
  const std::vector<proto::User>& Users() const { return users_; }
  const proto::User* FindUser(const std::string& id) const;
  std::string UserName(const std::string& id) const;
  std::optional<std::string> LockHolder(const proto::ObjectRef& o) const;
  bool HoldsLock(const proto::ObjectRef& o) const;
  bool IsLockPending(const proto::ObjectRef& o) const;
  std::vector<proto::LockInfo> Locks() const;
  const std::deque<Notice>& Notices() const { return notices_; }
  // Plugin manifests of the other users (and ours as the server has it), by user id.
  const std::map<std::string, proto::UserManifest>& Manifests() const { return manifests_; }

 private:
  void Send(const std::string& text);
  std::string NextId();
  void OpenTransport();
  void HandleWelcome(const proto::Incoming& in);
  void HandleHandshakeError(const proto::Incoming& in);
  void HandleLockResult(const proto::Incoming& in);
  void HandleLockChanged(const proto::Incoming& in);
  void LoseConnection(const std::string& reason);
  void RequestMissingLocks();
  void ScheduleRelease(const std::string& key, const proto::ObjectRef& o);
  void ReleaseDue(bool all);
  void UpsertUser(const proto::User& u);
  void ResetSessionState();

  Transport& transport_;
  Clock clock_;
  std::vector<SessionListener*> listeners_;
  Timing timing_;

  ConnectParams params_;
  ConnState state_ = ConnState::Disconnected;
  std::string status_;
  bool everConnected_ = false;
  bool retryWithPassword_ = false;
  bool usedToken_ = false;
  int attempt_ = 0;
  double nextAttempt_ = 0;
  double connectStarted_ = 0;
  double lastRecv_ = 0;
  double lastPing_ = 0;
  uint64_t idCounter_ = 0;
  std::string helloId_;

  std::string userId_;
  std::string token_;
  std::string serverVersion_;
  int64_t seq_ = 0;
  std::vector<proto::User> users_;
  std::map<std::string, proto::UserManifest> manifests_;

  std::map<std::string, proto::LockInfo> locks_;               // by object key
  std::map<std::string, std::vector<proto::ObjectRef>> pendingRequests_;  // request id -> objects
  std::set<std::string> pendingKeys_;
  std::set<std::string> quietRequests_;
  std::map<std::string, std::pair<double, proto::ObjectRef>> pendingRelease_;  // key -> (due, obj)

  std::set<std::string> selected_;  // track GUIDs
  proto::Presence presence_;
  bool presenceDirty_ = false;
  double lastPresenceSent_ = -1e9;

  std::deque<Notice> notices_;
};

}  // namespace reacollab
