#include "core/session_client.h"

#include <algorithm>
#include <cmath>

namespace reacollab {

using proto::ObjectRef;

const char* ToString(ConnState s) {
  switch (s) {
    case ConnState::Disconnected: return "disconnected";
    case ConnState::Connecting: return "connecting";
    case ConnState::Connected: return "connected";
    case ConnState::Reconnecting: return "reconnecting";
    case ConnState::Failed: return "failed";
  }
  return "?";
}

namespace {
constexpr size_t kMaxNotices = 20;

std::string DescribeError(const proto::Error& e) {
  if (e.code == "auth_failed") return "Login failed: " + (e.message.empty() ? e.code : e.message);
  if (e.code == "session_not_found")
    return "The session does not exist. Tick \"Create session\" to host it.";
  if (e.code == "unsupported_version") return "The server speaks a different protocol version.";
  return "Server error (" + e.code + ")" + (e.message.empty() ? "" : ": " + e.message);
}
}  // namespace

SessionClient::SessionClient(Transport& transport, Clock clock)
    : SessionClient(transport, std::move(clock), Timing{}) {}

SessionClient::SessionClient(Transport& transport, Clock clock, Timing timing)
    : transport_(transport), clock_(std::move(clock)), timing_(timing) {}

// ---------------------------------------------------------------------------
// Connection lifecycle
// ---------------------------------------------------------------------------

void SessionClient::Connect(const ConnectParams& params) {
  if (state_ != ConnState::Disconnected && state_ != ConnState::Failed) Disconnect();
  const bool sameIdentity = params.url == params_.url && params.session == params_.session &&
                            params.userName == params_.userName;
  params_ = params;
  if (!sameIdentity) token_.clear();
  ResetSessionState();
  for (SessionListener* l : listeners_) l->OnSessionEnded();
  everConnected_ = false;
  attempt_ = 0;
  OpenTransport();
}

void SessionClient::Disconnect() {
  if (state_ == ConnState::Connected) {
    std::vector<ObjectRef> mine;
    for (const auto& [key, l] : locks_)
      if (l.holder == userId_) mine.push_back(l.object);
    if (!mine.empty()) Send(proto::MakeLockRelease(NextId(), mine));
  }
  if (state_ == ConnState::Connected || state_ == ConnState::Connecting) transport_.Close();
  state_ = ConnState::Disconnected;
  status_ = "Disconnected";
  ResetSessionState();
  for (SessionListener* l : listeners_) l->OnSessionEnded();
}

void SessionClient::ResetSessionState() {
  users_.clear();
  manifests_.clear();
  locks_.clear();
  pendingRequests_.clear();
  pendingKeys_.clear();
  quietRequests_.clear();
  pendingRelease_.clear();
  userId_.clear();
  seq_ = 0;
}

void SessionClient::OpenTransport() {
  state_ = ConnState::Connecting;
  status_ = attempt_ == 0 ? "Connecting…" : "Reconnecting…";
  connectStarted_ = clock_();
  helloId_.clear();
  transport_.Open(params_.url);
}

void SessionClient::OnOpen() {
  if (state_ != ConnState::Connecting) return;
  proto::Hello h;
  h.session = params_.session;
  h.userName = params_.userName;
  h.color = params_.color;
  h.clientVersion = params_.clientVersion;
  h.reaperVersion = params_.reaperVersion;
  usedToken_ = !token_.empty() && !retryWithPassword_;
  if (usedToken_) {
    h.token = token_;
  } else {
    h.password = params_.password;
    h.create = params_.create;
    h.createPassword = params_.createPassword;
  }
  retryWithPassword_ = false;
  helloId_ = NextId();
  lastRecv_ = clock_();
  Send(proto::MakeHello(helloId_, h));
}

void SessionClient::OnClosed(const std::string& reason) {
  if (state_ == ConnState::Disconnected || state_ == ConnState::Failed) return;
  LoseConnection(reason);
}

void SessionClient::LoseConnection(const std::string& reason) {
  const bool wasConnected = state_ == ConnState::Connected;
  pendingRequests_.clear();
  pendingKeys_.clear();
  quietRequests_.clear();
  if (wasConnected)
    for (SessionListener* l : listeners_) l->OnConnectionLost();
  if (retryWithPassword_) {  // token was rejected: retry right away with the password
    state_ = ConnState::Reconnecting;
    nextAttempt_ = clock_();
    return;
  }
  if (!everConnected_) {
    state_ = ConnState::Failed;
    status_ = "Could not connect" + (reason.empty() ? std::string{} : ": " + reason);
    return;
  }
  for (auto& u : users_) u.online = false;
  ++attempt_;
  const double delay =
      std::min(timing_.reconnectMax, timing_.reconnectMin * std::pow(2.0, std::min(attempt_ - 1, 10)));
  state_ = ConnState::Reconnecting;
  nextAttempt_ = clock_() + delay;
  status_ = "Connection lost" + (reason.empty() ? std::string{} : " (" + reason + ")") + ", retrying…";
}

void SessionClient::OnMessage(const std::string& text) {
  if (state_ != ConnState::Connecting && state_ != ConnState::Connected) return;
  auto in = proto::Parse(text);
  if (!in) return;
  lastRecv_ = clock_();
  try {
    if (state_ == ConnState::Connecting) {
      if (in->type == "welcome") HandleWelcome(*in);
      else if (in->type == "error") HandleHandshakeError(*in);
      return;
    }
    if (in->type == "lock.result") {
      HandleLockResult(*in);
    } else if (in->type == "lock.changed") {
      HandleLockChanged(*in);
    } else if (in->type == "user.joined" || in->type == "user.left") {
      proto::User u = proto::ParseUserEvent(in->body);
      u.online = in->type == "user.joined";
      UpsertUser(u);
    } else if (in->type == "plugin.manifest") {
      proto::UserManifest m = proto::ParsePluginManifest(in->body);
      if (!m.userId.empty()) manifests_[m.userId] = std::move(m);
      for (SessionListener* l : listeners_) l->OnSessionMessage(*in);
    } else if (in->type == "presence") {
      auto [id, p] = proto::ParsePresence(in->body);
      for (auto& u : users_)
        if (u.id == id) u.presence = p;
    } else if (in->type == "op.ack" || in->type == "op.reject" || in->type == "op.broadcast" ||
               in->type == "sync.ops" || in->type == "sync.snapshot" || in->type == "history.result" ||
               in->type == "state.result" || in->type == "plugin.request" || in->type == "plugin.offer" ||
               in->type == "plugin.decline" || in->type == "plugin.received") {
      for (SessionListener* l : listeners_) l->OnSessionMessage(*in);
    } else if (in->type == "error") {
      const auto e = proto::ParseError(in->body);
      AddNotice(Notice{clock_(), {}, {}, DescribeError(e)});
      for (SessionListener* l : listeners_) l->OnSessionMessage(*in);
    }
    // pong: nothing to do (lastRecv_ already updated).
  } catch (const nlohmann::json::exception&) {
    // Malformed message from the server: ignore it.
  }
}

void SessionClient::HandleWelcome(const proto::Incoming& in) {
  const proto::Welcome w = proto::ParseWelcome(in.body);
  state_ = ConnState::Connected;
  everConnected_ = true;
  attempt_ = 0;
  userId_ = w.userId;
  token_ = w.token;
  seq_ = w.seq;
  serverVersion_ = w.serverVersion;
  users_ = w.users;
  manifests_.clear();
  for (auto& m : w.manifests)
    if (!m.userId.empty()) manifests_[m.userId] = std::move(m);
  locks_.clear();
  for (const auto& l : w.locks) locks_[l.object.Key()] = l;
  pendingRelease_.clear();
  lastPing_ = clock_();
  transport_.SetKeepAlive(proto::MakePing("keepalive"));
  status_ = "Connected to session \"" + params_.session + "\"";

  // Locks kept across a reconnect but no longer selected are released after the grace period.
  for (const auto& [key, l] : locks_)
    if (l.holder == userId_ && !(l.object.type == "track" && selected_.count(l.object.id)))
      ScheduleRelease(key, l.object);
  RequestMissingLocks();
  presenceDirty_ = true;
  for (SessionListener* l : listeners_) l->OnSessionStarted();
}

void SessionClient::HandleHandshakeError(const proto::Incoming& in) {
  const auto e = proto::ParseError(in.body);
  if (usedToken_ && e.code == "auth_failed") {
    token_.clear();  // expired (e.g. server restart): fall back to the password
    retryWithPassword_ = true;
    transport_.Close();
    LoseConnection("token expired");
    return;
  }
  transport_.Close();
  state_ = ConnState::Failed;
  status_ = DescribeError(e);
}

void SessionClient::Tick() {
  const double now = clock_();
  switch (state_) {
    case ConnState::Reconnecting:
      if (now >= nextAttempt_) OpenTransport();
      break;
    case ConnState::Connecting:
      if (now - connectStarted_ > timing_.handshakeTimeout) {
        transport_.Close();
        LoseConnection("timeout");
      }
      break;
    case ConnState::Connected:
      if (now - lastRecv_ > timing_.serverTimeout) {
        transport_.Close();
        LoseConnection("server not responding");
        break;
      }
      if (now - lastPing_ >= timing_.pingInterval) {
        lastPing_ = now;
        Send(proto::MakePing(NextId()));
      }
      ReleaseDue(false);
      if (presenceDirty_ && now - lastPresenceSent_ >= timing_.presenceInterval) {
        presenceDirty_ = false;
        lastPresenceSent_ = now;
        Send(proto::MakePresence(presence_));
      }
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// Locks
// ---------------------------------------------------------------------------

void SessionClient::SetSelectedTracks(const std::vector<std::string>& guids) {
  std::set<std::string> next(guids.begin(), guids.end());
  if (next == selected_) return;

  for (const auto& g : next) {
    const ObjectRef o = ObjectRef::Track(g);
    pendingRelease_.erase(o.Key());  // reselected within the grace period
    if (selected_.count(g) || state_ != ConnState::Connected) continue;
    // Newly selected and already known to be locked by someone else: tell the user now.
    if (auto h = LockHolder(o); h && *h != userId_)
      AddNotice(Notice{clock_(), o, UserName(*h), "locked by " + UserName(*h)});
  }
  for (const auto& g : selected_) {
    if (next.count(g)) continue;
    const ObjectRef o = ObjectRef::Track(g);
    if (HoldsLock(o)) ScheduleRelease(o.Key(), o);
  }
  selected_ = std::move(next);

  presence_.selectedTracks.assign(selected_.begin(), selected_.end());
  presenceDirty_ = true;
  if (state_ == ConnState::Connected) RequestMissingLocks();
}

void SessionClient::SetPresence(const proto::Presence& p) {
  proto::Presence next = p;
  next.selectedTracks = presence_.selectedTracks;  // owned by SetSelectedTracks
  if (next == presence_) return;
  presence_ = std::move(next);
  presenceDirty_ = true;
}

void SessionClient::RequestMissingLocks() {
  std::vector<ObjectRef> want;
  for (const auto& g : selected_) {
    const ObjectRef o = ObjectRef::Track(g);
    const std::string key = o.Key();
    if (pendingKeys_.count(key)) continue;
    auto it = locks_.find(key);
    if (it != locks_.end()) continue;  // held by me or by someone else
    want.push_back(o);
  }
  if (want.empty()) return;
  const std::string id = NextId();
  for (const auto& o : want) pendingKeys_.insert(o.Key());
  pendingRequests_[id] = want;
  Send(proto::MakeLockRequest(id, want));
}

void SessionClient::HandleLockResult(const proto::Incoming& in) {
  auto req = pendingRequests_.find(in.id);
  if (req == pendingRequests_.end()) return;
  for (const auto& o : req->second) pendingKeys_.erase(o.Key());
  pendingRequests_.erase(req);

  const bool quiet = quietRequests_.erase(in.id) > 0;

  const auto r = proto::ParseLockResult(in.body);
  for (const auto& o : r.granted) {
    locks_[o.Key()] = proto::LockInfo{o, userId_};
    if (!(o.type == "track" && selected_.count(o.id))) ScheduleRelease(o.Key(), o);
  }
  for (const auto& d : r.denied) {
    locks_[d.object.Key()] = d;
    if (!quiet)
      AddNotice(Notice{clock_(), d.object, UserName(d.holder), "locked by " + UserName(d.holder)});
  }
  for (SessionListener* l : listeners_) l->OnLocksChanged();
}

std::string SessionClient::RequestLocks(const std::vector<ObjectRef>& objs, int64_t ttlMs, bool quiet, bool atomic) {
  const std::string id = NextId();
  for (const auto& o : objs) pendingKeys_.insert(o.Key());
  pendingRequests_[id] = objs;
  if (quiet) quietRequests_.insert(id);
  Send(proto::MakeLockRequest(id, objs, ttlMs, atomic));
  return id;
}

void SessionClient::KeepLock(const ObjectRef& o) {
  auto it = pendingRelease_.find(o.Key());
  if (it != pendingRelease_.end()) it->second.first = clock_() + timing_.releaseGrace;
}

void SessionClient::HandleLockChanged(const proto::Incoming& in) {
  bool freed = false;
  for (const auto& c : proto::ParseLockChanged(in.body)) {
    if (c.holder.empty()) {
      locks_.erase(c.object.Key());
      pendingRelease_.erase(c.object.Key());
      freed = true;
    } else {
      locks_[c.object.Key()] = c;
    }
  }
  if (freed) RequestMissingLocks();  // a selected track became free: take it
  for (SessionListener* l : listeners_) l->OnLocksChanged();
}

void SessionClient::ScheduleRelease(const std::string& key, const ObjectRef& o) {
  pendingRelease_[key] = {clock_() + timing_.releaseGrace, o};
}

void SessionClient::ReleaseDue(bool all) {
  const double now = clock_();
  std::vector<ObjectRef> release;
  for (auto it = pendingRelease_.begin(); it != pendingRelease_.end();) {
    if (all || it->second.first <= now) {
      if (HoldsLock(it->second.second)) release.push_back(it->second.second);
      locks_.erase(it->first);
      it = pendingRelease_.erase(it);
    } else {
      ++it;
    }
  }
  if (!release.empty()) Send(proto::MakeLockRelease(NextId(), release));
}

// ---------------------------------------------------------------------------
// Queries & helpers
// ---------------------------------------------------------------------------

const proto::User* SessionClient::FindUser(const std::string& id) const {
  for (const auto& u : users_)
    if (u.id == id) return &u;
  return nullptr;
}

std::string SessionClient::UserName(const std::string& id) const {
  if (const auto* u = FindUser(id)) return u->name;
  return id.empty() ? std::string{} : "unknown user";
}

std::optional<std::string> SessionClient::LockHolder(const ObjectRef& o) const {
  auto it = locks_.find(o.Key());
  if (it == locks_.end()) return std::nullopt;
  return it->second.holder;
}

bool SessionClient::HoldsLock(const ObjectRef& o) const {
  auto h = LockHolder(o);
  return h && !userId_.empty() && *h == userId_;
}

bool SessionClient::IsLockPending(const ObjectRef& o) const { return pendingKeys_.count(o.Key()) > 0; }

std::vector<proto::LockInfo> SessionClient::Locks() const {
  std::vector<proto::LockInfo> out;
  for (const auto& [k, l] : locks_) out.push_back(l);
  return out;
}

void SessionClient::UpsertUser(const proto::User& u) {
  for (auto& existing : users_) {
    if (existing.id == u.id) {
      existing.name = u.name;
      existing.color = u.color;
      existing.online = u.online;
      if (u.presence) existing.presence = u.presence;
      return;
    }
  }
  users_.push_back(u);
}

void SessionClient::AddNotice(Notice n) {
  notices_.push_back(std::move(n));
  while (notices_.size() > kMaxNotices) notices_.pop_front();
}

void SessionClient::Send(const std::string& text) { transport_.Send(text); }

std::string SessionClient::NextId() { return "c" + std::to_string(++idCounter_); }

}  // namespace reacollab
