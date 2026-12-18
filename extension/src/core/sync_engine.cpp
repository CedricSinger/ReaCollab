#include "core/sync_engine.h"

#include <algorithm>

#include "core/chunk.h"
#include "core/fxfiles.h"
#include "core/render.h"
#include "core/project_state.h"
#include "core/sha256.h"

namespace reacollab {

using proto::ObjectRef;

namespace {

const ObjectRef kTrackList{"tracklist", "tracklist"};

bool IsTrack(const ObjectRef& o) { return o.type == "track"; }

std::optional<std::string> HashOf(const std::map<std::string, LocalObject>& m, const std::string& key) {
  auto it = m.find(key);
  if (it == m.end()) return std::nullopt;
  return Sha256Hex(it->second.state);
}

// Hashes of everything a state references: media of items and registered plugin files.
std::vector<std::string> MediaHashes(const std::string& state) {
  std::vector<std::string> out;
  for (const auto& [h, name] : chunk::MediaRefs(state)) out.push_back(h);
  for (const auto& [h, name] : fxfiles::Refs(state))
    if (std::find(out.begin(), out.end(), h) == out.end()) out.push_back(h);
  return out;
}

template <typename T>
bool Intersects(const std::set<T>& a, const std::set<T>& b) {
  for (const auto& x : a)
    if (b.count(x)) return true;
  return false;
}

}  // namespace

const char* ToString(SyncEngine::Phase p) {
  switch (p) {
    case SyncEngine::Phase::Offline: return "offline";
    case SyncEngine::Phase::Syncing: return "syncing";
    case SyncEngine::Phase::WaitingForHost: return "waiting_for_host";
    case SyncEngine::Phase::Ready: return "ready";
  }
  return "?";
}

const char* ToString(SyncEngine::DeferMode m) {
  switch (m) {
    case SyncEngine::DeferMode::Always: return "always";
    case SyncEngine::DeferMode::RecordingOnly: return "recording_only";
    case SyncEngine::DeferMode::Never: return "never";
  }
  return "?";
}

std::optional<SyncEngine::DeferMode> ParseDeferMode(const std::string& s) {
  for (auto m : {SyncEngine::DeferMode::Always, SyncEngine::DeferMode::RecordingOnly, SyncEngine::DeferMode::Never})
    if (s == ToString(m)) return m;
  return std::nullopt;
}

SyncEngine::SyncEngine(SessionClient& client, Project& project, BlobTransfer& blobs, Clock clock)
    : SyncEngine(client, project, blobs, std::move(clock), Timing{}) {}

SyncEngine::SyncEngine(SessionClient& client, Project& project, BlobTransfer& blobs, Clock clock,
                       Timing timing)
    : client_(client), project_(project), blobs_(blobs), clock_(std::move(clock)), timing_(timing) {}

// ---------------------------------------------------------------------------
// Session lifecycle
// ---------------------------------------------------------------------------

void SyncEngine::Reset() {
  objs_.clear();
  seq_ = -1;
  ownSeqs_.clear();
  catchUp_ = false;
  mediaOnServer_.clear();
  downloading_.clear();
  refresh_.clear();
  incoming_.clear();
  held_.clear();
  fetched_.clear();
  retryFetch_.clear();
  outgoing_.reset();
  outgoingFromEarlierConnection_ = false;
  lockWait_.clear();
  syncRequestId_.clear();
  syncAnswered_ = false;
  strictNext_ = false;
  dirty_ = true;
  lastChange_ = -1e9;
  lastScan_ = -1e9;
  holdUntil_ = 0;
  lastCount_ = -1;
  history_.Clear();
  historyRequestId_.clear();
  historyLoaded_ = false;
  revert_.reset();
}

void SyncEngine::OnSessionStarted() {
  const std::string key = client_.SessionKey();
  if (key != sessionKey_) {
    Reset();
    sessionKey_ = key;
  }
  StartSync();
}

void SyncEngine::StartSync() {
  phase_ = Phase::Syncing;
  incoming_.clear();
  held_.clear();
  lockWait_.clear();
  catchUp_ = false;
  syncAnswered_ = false;
  if (outgoing_) outgoingFromEarlierConnection_ = true;
  syncRequestId_ = client_.NextRequestId();
  client_.SendText(proto::MakeSyncSince(syncRequestId_, seq_));
}

void SyncEngine::OnConnectionLost() {
  phase_ = Phase::Offline;
  lockWait_.clear();
  historyRequestId_.clear();  // asked again after the reconnect
  if (revert_) FailRevert("the connection was lost");
}

void SyncEngine::OnSessionEnded() {
  Reset();
  sessionKey_.clear();
  phase_ = Phase::Offline;
}

void SyncEngine::OnSessionMessage(const proto::Incoming& in) {
  try {
    if (in.type == "sync.snapshot" || in.type == "sync.ops") {
      if (in.id == syncRequestId_ && !syncAnswered_) HandleSyncResponse(in);
    } else if (in.type == "op.broadcast") {
      Incoming x{proto::ParseTransaction(in.body)};
      RecordHistory(x.tx);
      if (syncAnswered_) incoming_.push_back(std::move(x));
      else held_.push_back(std::move(x));
    } else if (in.type == "history.result" || (in.type == "error" && in.id == historyRequestId_)) {
      if (in.id != historyRequestId_) return;
      historyRequestId_.clear();
      if (in.type == "history.result") {
        history_.AddPage(proto::ParseHistoryResult(in.body));
        historyLoaded_ = true;
      }
    } else if (revert_ && !revert_->stateRequestId.empty() && in.id == revert_->stateRequestId) {
      if (in.type == "state.result") PlanRestore(*revert_, proto::ParseStateResult(in.body));
      else FailRevert("the server could not give the state at that point");
    } else if (outgoing_ && outgoing_->sent && in.id == outgoing_->requestId) {
      if (in.type == "op.ack") {
        HandleAck(proto::ParseOpAck(in.body));
      } else if (in.type == "op.reject") {
        HandleReject(proto::ParseOpReject(in.body));
      } else if (in.type == "error") {  // e.g. the commit failed on the server: try again later
        outgoing_.reset();
        dirty_ = true;
        holdUntil_ = clock_() + timing_.retryDelay;
      }
    }
  } catch (const nlohmann::json::exception&) {
    // Malformed message: ignore.
  }
}

void SyncEngine::HandleSyncResponse(const proto::Incoming& in) {
  syncAnswered_ = true;
  if (in.type == "sync.snapshot") {
    const auto s = proto::ParseSnapshot(in.body);
    if (s.objects.empty()) {
      // The session has no project yet: nothing to apply. The host publishes its project
      // (Detect sees every local object as new); others wait for it.
      seq_ = s.seq;
      AdvanceSeq();
    } else {
      Incoming x;
      x.snapshot = true;
      x.seq = s.seq;
      for (const auto& o : s.objects) {
        proto::Op op;
        op.kind = "edit";
        op.object = o.object;
        op.afterHash = o.hash;
        op.seq = o.seq;
        x.tx.ops.push_back(std::move(op));
      }
      incoming_.push_back(std::move(x));
    }
    // The history may have a gap now: load it again.
    if (historyLoaded_) {
      history_.Clear();
      historyLoaded_ = false;
    }
  } else {
    for (auto& tx : proto::ParseSyncOps(in.body).transactions) {
      RecordHistory(tx);
      incoming_.push_back(Incoming{std::move(tx)});
    }
  }
  for (auto& h : held_) incoming_.push_back(std::move(h));
  held_.clear();
}

void SyncEngine::OnLocksChanged() {
  if (lockWait_.empty()) return;
  for (auto it = lockWait_.begin(); it != lockWait_.end();)
    it = client_.IsLockPending(it->second) ? std::next(it) : lockWait_.erase(it);
  if (lockWait_.empty()) {
    dirty_ = true;
    lastChange_ = -1e9;  // re-check right away
  }
}

// ---------------------------------------------------------------------------
// Tick
// ---------------------------------------------------------------------------

void SyncEngine::SetTransport(bool playing, bool recording) {
  playing_ = playing;
  recording_ = recording;
}

// Only in Ready: joining and catching up after a reconnect are applied right away.
bool SyncEngine::Deferring() const {
  if (phase_ != Phase::Ready) return false;
  switch (deferMode_) {
    case DeferMode::Always: return playing_ || recording_;
    case DeferMode::RecordingOnly: return recording_;
    case DeferMode::Never: return false;
  }
  return false;
}

void SyncEngine::Tick() {
  if (phase_ == Phase::Offline) return;
  const double now = clock_();

  // During playback incoming changes are held back (§8): merged per object and their
  // states downloaded, but applied only after stop. A track we hold that has held-back
  // changes is about to be edited on top of them, so they are applied right away.
  if (!incoming_.empty() && Deferring() && !catchUp_ && !HoldsPendingObject()) {
    Coalesce();
    for (auto& in : incoming_) StatesAvailable(in);  // download now, apply later
  } else if (!incoming_.empty()) {
    ProcessIncoming();
  }
  if (incoming_.empty()) catchUp_ = false;

  if (phase_ == Phase::Syncing && syncAnswered_ && incoming_.empty()) {
    if (outgoing_ && outgoingFromEarlierConnection_) {
      // Not in the missed transactions, so the server never committed it: detect again.
      outgoing_.reset();
      dirty_ = true;
    }
    outgoingFromEarlierConnection_ = false;
    if (ServerHasProject() || client_.IsHost()) {
      phase_ = Phase::Ready;
    } else {
      phase_ = Phase::WaitingForHost;
      strictNext_ = true;
    }
  }
  if (phase_ == Phase::WaitingForHost && ServerHasProject() && incoming_.empty()) phase_ = Phase::Ready;
  if (phase_ != Phase::Ready) return;
  if (!refresh_.empty() && incoming_.empty() && !Deferring()) RefreshMedia();

  const int count = project_.ChangeCount();
  if (count != lastCount_) {
    lastCount_ = count;
    dirty_ = true;
    unreadEdits_ = true;
    lastChange_ = now;
  }
  // Not every change bumps the change count (e.g. some API calls without an undo point).
  if (!dirty_ && now - lastScan_ >= timing_.rescanInterval) dirty_ = true;
  if (!historyLoaded_ && historyRequestId_.empty()) RequestHistory(0);

  // Incoming changes are normally applied before looking for local ones; held-back ones
  // do not stop local changes from being sent (Detect checks for overlaps).
  const bool waitForIncoming = !incoming_.empty() && !(Deferring() && !catchUp_);
  if (dirty_ && !outgoing_ && lockWait_.empty() && !waitForIncoming && now - lastChange_ >= timing_.debounce &&
      now >= holdUntil_) {
    dirty_ = false;
    unreadEdits_ = false;
    lastScan_ = now;
    Detect();
  }
  if (revert_) StepRevert(now);
}

// ---------------------------------------------------------------------------
// Incoming transactions
// ---------------------------------------------------------------------------

bool SyncEngine::StatesAvailable(Incoming& in) {
  if (!in.snapshot && outgoing_ && outgoing_->sent && in.tx.txId == outgoing_->txId)
    return true;  // our own transaction: we have the states
  if (in.snapshot && !in.prepared) {
    // States we already have locally need no download.
    const auto local = project_.ReadAll();
    for (const auto& op : in.tx.ops) {
      auto it = local.find(op.object.Key());
      if (it != local.end() && op.afterHash && Sha256Hex(it->second.state) == *op.afterHash)
        fetched_[*op.afterHash] = it->second.state;
    }
    in.prepared = true;
  }
  const double now = clock_();
  bool ok = true;
  for (const auto& op : in.tx.ops) {
    if (!op.afterHash || op.afterState) continue;
    if (Applied(in, op)) continue;
    const std::string& h = *op.afterHash;
    if (fetched_.count(h)) continue;
    if (const ObjInfo* o = FindObj(op.object.Key()); o && o->serverHash == h && o->serverState) {
      fetched_[h] = *o->serverState;
      continue;
    }
    ok = false;
    if (fetching_.count(h)) continue;
    if (auto r = retryFetch_.find(h); r != retryFetch_.end() && now < r->second) continue;
    fetching_.insert(h);
    blobs_.Fetch(h);
  }
  return ok;
}

void SyncEngine::OnBlobFetched(const std::string& hash, std::optional<std::string> data) {
  if (!fetching_.erase(hash)) return;
  if (data && Sha256Hex(*data) == hash) {
    if (revert_) revert_->states[hash] = *data;  // kept apart: fetched_ is pruned while applying
    fetched_[hash] = std::move(*data);
    retryFetch_.erase(hash);
  } else {
    retryFetch_[hash] = clock_() + timing_.retryDelay;
  }
}

void SyncEngine::ProcessIncoming() {
  size_t n = 0;
  while (n < incoming_.size() && StatesAvailable(incoming_[n])) ++n;
  if (n > 0) ApplyIncoming(n);
}

// Already applied, or one of ours (e.g. again in a sync answer after a reconnect).
bool SyncEngine::Applied(const Incoming& in, const proto::Op& op) const {
  return !in.snapshot && op.seq != 0 && (op.seq <= seq_ || ownSeqs_.count(op.seq));
}

// seq_ means "everything up to here is applied". Our own seqs come with the ack, possibly
// before others' lower seqs are applied (still downloading, or held back during playback),
// so they only move seq_ once the gap below them is closed.
void SyncEngine::AdvanceSeq() {
  ownSeqs_.erase(ownSeqs_.begin(), ownSeqs_.upper_bound(seq_));
  while (!ownSeqs_.empty() && *ownSeqs_.begin() == seq_ + 1) {
    ++seq_;
    ownSeqs_.erase(ownSeqs_.begin());
  }
}

// Merges consecutive held-back transactions into one that keeps only the latest op per
// object: during long playback only the newest state of each object matters. Snapshots
// and our own transaction (seen again after a reconnect) stay separate.
void SyncEngine::Coalesce() {
  if (incoming_.size() < 2) return;
  auto mergeable = [&](const Incoming& in) {
    return !in.snapshot && !(outgoing_ && in.tx.txId == outgoing_->txId);
  };
  std::deque<Incoming> out;
  for (auto& in : incoming_) {
    if (out.empty() || !mergeable(out.back()) || !mergeable(in)) {
      out.push_back(std::move(in));
      continue;
    }
    Incoming& m = out.back();
    if (!m.merged) {
      for (const auto& op : m.tx.ops) {
        m.authors[op.object.Key()] = m.tx.author;
        m.seq = std::max(m.seq, op.seq);
      }
      m.merged = true;
      m.tx.txId.clear();
      m.tx.author.clear();
    }
    for (auto& op : in.tx.ops) {
      const std::string key = op.object.Key();
      m.authors[key] = in.tx.author;
      m.seq = std::max(m.seq, op.seq);
      auto it = std::find_if(m.tx.ops.begin(), m.tx.ops.end(),
                             [&](const proto::Op& o) { return o.object.Key() == key; });
      if (it != m.tx.ops.end()) *it = std::move(op);
      else m.tx.ops.push_back(std::move(op));
    }
  }
  incoming_ = std::move(out);

  // Downloaded states of replaced ops are not needed anymore.
  std::set<std::string> used;
  for (const auto& in : incoming_)
    for (const auto& op : in.tx.ops)
      if (op.afterHash) used.insert(*op.afterHash);
  for (auto it = fetched_.begin(); it != fetched_.end();)
    it = used.count(it->first) ? std::next(it) : fetched_.erase(it);
}

bool SyncEngine::HoldsPendingObject() const {
  for (const auto& in : incoming_)
    for (const auto& op : in.tx.ops)
      if (!Applied(in, op) && client_.HoldsLock(op.object)) return true;
  return false;
}

std::map<std::string, std::string> SyncEngine::PendingAuthors() const {
  std::map<std::string, std::string> out;
  for (const auto& in : incoming_)
    for (const auto& op : in.tx.ops) {
      if (Applied(in, op)) continue;
      const std::string key = op.object.Key();
      auto a = in.authors.find(key);
      out[key] = a != in.authors.end() ? a->second : in.tx.author;
    }
  for (const auto& in : held_)
    for (const auto& op : in.tx.ops) out[op.object.Key()] = in.tx.author;
  return out;
}

void SyncEngine::ApplyIncoming(size_t count) {
  struct Final {
    ObjectRef ref;
    std::optional<std::string> hash;
    std::optional<std::string> state;
  };
  std::map<std::string, Final> final;
  bool strict = strictNext_;
  bool snapshot = false;
  int64_t maxSeq = seq_;

  for (size_t i = 0; i < count; ++i) {
    Incoming& in = incoming_[i];
    if (in.snapshot) {
      strict = snapshot = true;
      final.clear();  // a snapshot replaces whatever came before it
      maxSeq = std::max(maxSeq, in.seq);
    } else if (outgoing_ && outgoing_->sent && in.tx.txId == outgoing_->txId) {
      // Our own transaction, committed while the ack was lost (reconnect).
      proto::OpAck ack{in.tx.txId, {}, {}};
      for (const auto& op : in.tx.ops) ack.seqs.push_back(op.seq);
      HandleAck(ack);
      for (const auto& op : in.tx.ops) maxSeq = std::max(maxSeq, op.seq);
      continue;
    }
    if (in.merged) maxSeq = std::max(maxSeq, in.seq);  // includes the replaced ops
    for (const auto& op : in.tx.ops) {
      if (Applied(in, op)) continue;
      Final f{op.object, op.afterHash, std::nullopt};
      if (op.afterHash) {
        if (op.afterState) {
          f.state = *op.afterState;
        } else if (auto it = fetched_.find(*op.afterHash); it != fetched_.end()) {
          f.state = it->second;
        } else {
          continue;  // cannot happen (StatesAvailable checked it); never apply a guess
        }
      }
      final[op.object.Key()] = std::move(f);
      maxSeq = std::max(maxSeq, op.seq);
    }
  }
  incoming_.erase(incoming_.begin(), incoming_.begin() + long(count));
  if (incoming_.empty()) fetched_.clear();

  if (snapshot)  // the server has nothing else
    for (auto& [key, o] : objs_)
      if (!final.count(key)) o.serverHash = o.serverState = std::nullopt;

  const auto local = project_.ReadAll();
  std::vector<Change> changes;
  for (const auto& [key, f] : final) {
    ObjInfo& o = Obj(f.ref);
    o.serverHash = f.hash;
    o.serverState = f.state;
    const auto lh = HashOf(local, key);
    if (!f.state) {
      if (lh && IsTrack(f.ref)) changes.push_back({f.ref, std::nullopt});
      else o.localBase = std::nullopt;
    } else if (lh != f.hash) {
      changes.push_back({f.ref, f.state});
    } else {
      o.localBase = f.hash;
    }
  }
  if (strict)  // joining: local tracks the session does not have go away
    for (const auto& [key, lo] : local)
      if (IsTrack(lo.object) && !final.count(key)) changes.push_back({lo.object, std::nullopt});

  ApplyAndRecord(changes, local);
  seq_ = std::max(seq_, maxSeq);
  AdvanceSeq();
  if (strict && ServerHasProject()) strictNext_ = false;
}

// Applies changes, then records what the project looks like now. Objects the changes
// touched get their new local base. Others that changed only as a side effect (e.g. a
// send removed with its source track) are absorbed too, unless they had unsent local edits.
void SyncEngine::ApplyAndRecord(std::vector<Change> changes, const std::map<std::string, LocalObject>& before) {
  if (changes.empty()) return;

  // Tracks the new tracklist lists but that are missing here get their server state.
  std::set<std::string> inChanges;
  for (const auto& c : changes) inChanges.insert(c.object.Key());
  for (size_t i = 0, n = changes.size(); i < n; ++i) {
    if (!(changes[i].object == kTrackList) || !changes[i].state) continue;
    if (auto list = state::ParseTrackList(*changes[i].state))
      for (const auto& e : *list) {
        const std::string key = ObjectRef::Track(e.guid).Key();
        if (before.count(key) || inChanges.count(key)) continue;
        if (const ObjInfo* o = FindObj(key); o && o->serverState) {
          changes.push_back({o->ref, o->serverState});
          inChanges.insert(key);
        }
      }
  }

  if (project_.ChangeCount() != lastCount_) dirty_ = true;  // user edits not seen yet
  FetchMedia(changes);
  project_.Apply(changes);
  for (const auto& [obj, text] : project_.TakeWarnings()) Tell(obj, text);
  const auto after = project_.ReadAll();
  lastCount_ = project_.ChangeCount();
  lastLocal_.clear();
  for (const auto& [key, lo] : after) lastLocal_[key] = Sha256Hex(lo.state);

  for (const auto& [key, lo] : after) {
    const std::string h = Sha256Hex(lo.state);
    ObjInfo& o = Obj(lo.object);
    auto b = before.find(key);
    if (inChanges.count(key) || b == before.end()) {
      o.localBase = h;
    } else if (o.localBase == Sha256Hex(b->second.state)) {
      o.localBase = h;  // was clean: a side effect, not a local edit
    }
  }
  for (const auto& c : changes)
    if (!after.count(c.object.Key())) Obj(c.object).localBase = std::nullopt;

  // Tracks added here but not sent yet stay after the applied track list. They are a local
  // change of the track list, so its base is what was applied, not what is there now.
  for (const auto& c : changes) {
    if (!(c.object == kTrackList) || !c.state) continue;
    auto it = after.find(kTrackList.Key());
    const auto applied = state::ParseTrackList(*c.state);
    const auto now = it != after.end() ? state::ParseTrackList(it->second.state) : std::nullopt;
    if (!applied || !now) continue;
    std::set<std::string> listed;
    for (const auto& e : *applied) listed.insert(e.guid);
    for (const auto& e : *now)
      if (!listed.count(e.guid)) {
        Obj(kTrackList).localBase = Sha256Hex(*c.state);
        break;
      }
  }
}

bool SyncEngine::ServerHasProject() const {
  const ObjInfo* o = FindObj(kTrackList.Key());
  return o && o->serverHash;
}

// ---------------------------------------------------------------------------
// Local changes
// ---------------------------------------------------------------------------

void SyncEngine::Detect() {
  const auto local = project_.ReadAll();
  if (statesObserver_) statesObserver_(local);
  std::map<std::string, std::optional<std::string>> hashes;
  std::map<std::string, ObjectRef> refs;
  lastLocal_.clear();
  for (const auto& [key, lo] : local) {
    hashes[key] = Sha256Hex(lo.state);
    refs[key] = lo.object;
    lastLocal_[key] = *hashes[key];
  }
  for (const auto& [key, o] : objs_)
    if (!refs.count(key)) {
      hashes[key] = std::nullopt;
      refs[key] = o.ref;
    }

  std::set<std::string> changed;
  for (const auto& [key, h] : hashes) {
    const ObjInfo* o = FindObj(key);
    if (h != (o ? o->localBase : std::nullopt)) changed.insert(key);
  }
  if (changed.empty()) return;
  // Rendered audio (§12.5) goes in transactions of its own: it is not an edit of the user
  // (not undoable, own label). User edits first; the renders on the next round.
  bool onlyRenders = true;
  for (const auto& key : changed) onlyRenders = onlyRenders && render::IsRender(refs[key]);
  if (!onlyRenders) {
    bool any = false;
    for (auto it = changed.begin(); it != changed.end();)
      if (render::IsRender(refs[*it])) {
        it = changed.erase(it);
        any = true;
      } else {
        ++it;
      }
    if (any) dirty_ = true;
  }

  // Held back during playback: a local change to an object someone else changed in the
  // meantime is based on an old version. Their version wins (they committed first): apply
  // everything held back now, then look again.
  if (!incoming_.empty()) {
    const auto pending = PendingAuthors();
    std::vector<std::pair<ObjectRef, std::string>> conflicts;  // object, author
    for (const auto& key : changed)
      if (auto it = pending.find(key); it != pending.end()) conflicts.emplace_back(refs[key], it->second);
    if (!conflicts.empty()) {
      size_t shown = 0;
      for (const auto& [ref, author] : conflicts) {
        if (++shown > 3) break;
        const std::string who = author.empty() ? "Someone" : client_.UserName(author);
        Tell(ref, who + " changed " + project_.DisplayName(ref) +
                      " while you were playing; your change was replaced with theirs.");
      }
      catchUp_ = true;
      dirty_ = true;
      return;
    }
  }

  // A new media file is still being hashed (or recording is still running): its state is
  // not final yet. Look again shortly.
  for (const auto& key : changed)
    if (auto it = local.find(key); it != local.end() && it->second.incomplete) {
      dirty_ = true;
      holdUntil_ = clock_() + timing_.mediaWait;
      return;
    }

  // Who may change what: objects held by someone else are reverted (with everything
  // tied to them); objects nobody holds are locked first.
  std::set<std::string> denied, missing;
  for (const auto& key : changed) {
    const auto holder = client_.LockHolder(refs[key]);
    if (holder && *holder != client_.UserId()) denied.insert(key);
    else if (!holder) missing.insert(key);
  }
  if (!denied.empty()) {
    const auto revert = RevertClosure(denied, changed, local);
    std::map<std::string, ObjectRef> what;
    for (const auto& k : revert) what[k] = refs[k];
    Revert(what, denied, local);
    for (const auto& k : revert) {
      changed.erase(k);
      missing.erase(k);
    }
  }
  if (!missing.empty()) {
    std::vector<ObjectRef> tracks, globals;
    for (const auto& key : missing) {
      const ObjectRef& r = refs[key];
      lockWait_[key] = r;
      if (client_.IsLockPending(r)) continue;  // e.g. just selected: wait for that request
      (IsTrack(r) ? tracks : globals).push_back(r);
    }
    if (!tracks.empty()) client_.RequestLocks(tracks, 0, true);
    if (!globals.empty()) client_.RequestLocks(globals, 2000, true);  // implicit lock (§7)
    dirty_ = true;
    return;
  }
  if (changed.empty()) return;

  Outgoing out;
  out.txId = proto::NewUuid();
  out.label = onlyRenders ? std::string("Rendered audio") : proto::TruncateLabel(project_.UndoLabel());
  for (const auto& key : changed) {
    const ObjInfo* o = FindObj(key);
    const auto serverHash = o ? o->serverHash : std::nullopt;
    proto::Op op;
    op.opId = proto::NewUuid();
    op.object = refs[key];
    op.beforeHash = serverHash;
    if (!hashes[key]) {
      if (!serverHash) {  // created and deleted again before it was ever sent
        Obj(op.object).localBase = std::nullopt;
        continue;
      }
      op.kind = "delete";
    } else {
      op.kind = serverHash ? "edit" : "create";
      op.afterHash = hashes[key];
      op.afterState = local.at(key).state;
      op.mediaRefs = MediaHashes(*op.afterState);
    }
    out.ops.push_back(std::move(op));
  }
  if (!out.ops.empty()) Submit(std::move(out));
}

std::set<std::string> SyncEngine::RevertClosure(std::set<std::string> r, const std::set<std::string>& changed,
                                                const std::map<std::string, LocalObject>& local) const {
  // Tracks created or deleted are tied to the tracklist; tracks an item moved between are
  // tied to each other. Reverting only one side would lose data.
  std::set<std::string> createdOrDeleted;
  std::map<std::string, std::pair<std::set<std::string>, std::set<std::string>>> moves;  // added, removed
  for (const auto& key : changed) {
    const ObjInfo* o = FindObj(key);
    auto it = local.find(key);
    const bool isTrack = it != local.end() ? IsTrack(it->second.object) : (o && IsTrack(o->ref));
    if (!isTrack) continue;
    const bool hadBase = o && o->localBase;
    if ((it != local.end()) != hadBase) createdOrDeleted.insert(key);
    const auto now = it != local.end() ? chunk::ItemGuids(it->second.state) : std::set<std::string>{};
    const auto was = o && o->serverState ? chunk::ItemGuids(*o->serverState) : std::set<std::string>{};
    auto& [added, removed] = moves[key];
    for (const auto& g : now)
      if (!was.count(g)) added.insert(g);
    for (const auto& g : was)
      if (!now.count(g)) removed.insert(g);
  }

  const std::string tl = kTrackList.Key();
  for (bool grew = true; grew;) {
    grew = false;
    auto add = [&](const std::string& k) {
      if (r.insert(k).second) grew = true;
    };
    if (r.count(tl))
      for (const auto& k : createdOrDeleted) add(k);
    if (changed.count(tl))
      for (const auto& k : createdOrDeleted)
        if (r.count(k)) add(tl);
    for (const auto& [a, am] : moves) {
      if (!r.count(a)) continue;
      for (const auto& [b, bm] : moves)
        if (!r.count(b) && (Intersects(am.first, bm.second) || Intersects(am.second, bm.first))) add(b);
    }
  }
  return r;
}

void SyncEngine::Revert(const std::map<std::string, ObjectRef>& what, const std::set<std::string>& denied,
                        const std::map<std::string, LocalObject>& local) {
  std::vector<Change> changes;
  std::vector<std::pair<ObjectRef, std::string>> told;  // (object, name) before it changes
  for (const auto& [key, ref] : what) {
    const ObjInfo* o = FindObj(key);
    if (o && o->serverState) changes.push_back({ref, o->serverState});
    else if (IsTrack(ref)) changes.push_back({ref, std::nullopt});  // never synced: remove
    else continue;
    told.emplace_back(ref, project_.DisplayName(ref));
  }
  ApplyAndRecord(changes, local);

  std::string holderName;
  for (const auto& key : denied)
    if (auto it = what.find(key); it != what.end())
      if (auto h = client_.LockHolder(it->second)) {
        holderName = client_.UserName(*h);
        break;
      }
  const std::string why = holderName.empty() ? "someone else is editing it" : holderName + " is editing it";
  size_t shown = 0;
  for (const auto& [ref, name] : told) {
    if (++shown > 3) break;
    Tell(ref, "Undid your change to " + name + ": " + why);
  }
}

bool SyncEngine::SendsInline(const std::string& state) const {
  return state.size() <= timing_.inlineLimit && proto::IsValidUtf8(state);
}

void SyncEngine::Submit(Outgoing out) {
  for (const auto& op : out.ops)
    if (op.afterState && !SendsInline(*op.afterState) && out.uploads.insert(*op.afterHash).second)
      blobs_.Store(*op.afterHash, *op.afterState);
  // Media must be on the server before the transaction (otherwise: missing_media).
  if (media_)
    for (const auto& op : out.ops)
      for (const auto& h : op.mediaRefs)
        if (!mediaOnServer_.count(h)) out.mediaUploads.insert(h);
  outgoing_ = std::move(out);
  const auto media = outgoing_->mediaUploads;
  for (const auto& h : media) media_->Upload(h);
  if (outgoing_->uploads.empty() && outgoing_->mediaUploads.empty()) SendOutgoing();
}

void SyncEngine::SendOutgoing() {
  std::vector<proto::Op> ops = outgoing_->ops;
  for (auto& op : ops)
    if (op.afterState && !SendsInline(*op.afterState)) op.afterState.reset();  // uploaded
  outgoing_->requestId = client_.NextRequestId();
  outgoing_->sent = true;
  client_.SendText(proto::MakeOpSubmit(outgoing_->requestId, outgoing_->txId, ops, outgoing_->label));
}

void SyncEngine::OnBlobStored(const std::string& hash, bool ok) {
  if (!outgoing_ || outgoing_->sent || !outgoing_->uploads.count(hash)) return;
  if (!ok) {
    Tell({}, "Uploading a change failed; retrying.");
    outgoing_.reset();
    dirty_ = true;
    holdUntil_ = clock_() + timing_.retryDelay;
    return;
  }
  outgoing_->uploads.erase(hash);
  if (outgoing_->uploads.empty() && outgoing_->mediaUploads.empty()) SendOutgoing();
}

void SyncEngine::OnMediaUploaded(const std::string& hash, bool ok) {
  if (ok) mediaOnServer_.insert(hash);
  if (!outgoing_ || outgoing_->sent || !outgoing_->mediaUploads.count(hash)) return;
  if (!ok) {
    Tell({}, "Uploading a media file failed; trying again shortly.");
    outgoing_.reset();
    dirty_ = true;
    holdUntil_ = clock_() + 5 * timing_.retryDelay;
    return;
  }
  outgoing_->mediaUploads.erase(hash);
  if (outgoing_->uploads.empty() && outgoing_->mediaUploads.empty()) SendOutgoing();
}

void SyncEngine::OnMediaReady(const std::string& hash) {
  if (!downloading_.erase(hash)) return;
  for (const auto& [key, o] : objs_)
    if (o.serverState && o.serverState->find(hash) != std::string::npos) refresh_.insert(key);
}

// Objects whose media arrived after they were applied show it as offline: apply them again
// (REAPER opens the file then). Objects with unsent local edits wait until those are sent.
void SyncEngine::RefreshMedia() {
  const auto local = project_.ReadAll();
  std::vector<Change> changes;
  for (auto it = refresh_.begin(); it != refresh_.end();) {
    const ObjInfo* o = FindObj(*it);
    auto lo = local.find(*it);
    if (!o || !o->serverState || lo == local.end()) {
      it = refresh_.erase(it);  // gone in the meantime
    } else if (Sha256Hex(lo->second.state) != o->localBase) {
      ++it;
    } else {
      changes.push_back({o->ref, o->serverState});
      it = refresh_.erase(it);
    }
  }
  ApplyAndRecord(changes, local);
}

// Called with states from the server (applied, reverted to or refreshed): their media is on
// the server; get what is missing here.
void SyncEngine::FetchMedia(const std::vector<Change>& applied) {
  for (const auto& c : applied) {
    if (!c.state) continue;
    for (const auto& [h, name] : chunk::MediaRefs(*c.state)) {
      mediaOnServer_.insert(h);
      if (media_ && !downloading_.count(h) && !media_->HasLocal(h)) {
        downloading_.insert(h);
        media_->Download({h, name});
      }
    }
    for (const auto& [h, name] : fxfiles::Refs(*c.state)) {
      mediaOnServer_.insert(h);
      if (media_ && !downloading_.count(h) && !media_->HasLocal(h)) {
        downloading_.insert(h);
        media_->DownloadPluginFile({h, name});
      }
    }
  }
}

std::vector<SyncEngine::ServerObject> SyncEngine::ServerObjects() const {
  std::vector<ServerObject> out;
  for (const auto& [key, o] : objs_)
    if (o.serverHash && o.serverState) out.push_back({o.ref, *o.serverHash, *o.serverState});
  return out;
}

bool SyncEngine::Clean(const proto::ObjectRef& ref) const {
  const std::string key = ref.Key();
  const ObjInfo* o = FindObj(key);
  if (!o || !o->serverHash || !o->localBase || unreadEdits_) return false;
  auto l = lastLocal_.find(key);
  if (l == lastLocal_.end() || l->second != *o->localBase) return false;
  if (PendingAuthors().count(key) || lockWait_.count(key) || refresh_.count(key)) return false;
  if (outgoing_)
    for (const auto& op : outgoing_->ops)
      if (op.object == ref) return false;
  return true;
}

size_t SyncEngine::MediaUploads() const { return outgoing_ ? outgoing_->mediaUploads.size() : 0; }

void SyncEngine::HandleAck(const proto::OpAck& ack) {
  proto::Transaction tx{outgoing_->txId, client_.UserId(), ack.ts, outgoing_->label, {}};
  for (size_t i = 0; i < outgoing_->ops.size(); ++i) {
    const proto::Op& op = outgoing_->ops[i];
    ObjInfo& o = Obj(op.object);
    o.serverHash = op.afterHash;
    o.serverState = op.afterHash ? op.afterState : std::nullopt;
    // A revert was applied before it was sent; its local base is what REAPER read back.
    if (outgoing_->revertWhat.empty()) o.localBase = op.afterHash;
    mediaOnServer_.insert(op.mediaRefs.begin(), op.mediaRefs.end());
    client_.KeepLock(op.object);
    proto::Op h = op;
    h.afterState.reset();
    h.seq = i < ack.seqs.size() ? ack.seqs[i] : 0;
    tx.ops.push_back(std::move(h));
  }
  RecordHistory(tx);
  ownSeqs_.insert(ack.seqs.begin(), ack.seqs.end());
  AdvanceSeq();
  outgoing_.reset();
  dirty_ = true;
}

void SyncEngine::HandleReject(const proto::OpReject& r) {
  const Outgoing out = std::move(*outgoing_);
  outgoing_.reset();
  dirty_ = true;
  holdUntil_ = clock_() + timing_.retryDelay;

  if (r.reason == "missing_state") return;  // detect and send again
  if (r.reason == "missing_media") {  // the server lost it (or we were wrong): upload again
    for (const auto& h : r.missing) mediaOnServer_.erase(h);
    return;
  }

  std::map<std::string, ObjectRef> what;
  for (const auto& op : out.ops) what[op.object.Key()] = op.object;
  std::set<std::string> denied;
  for (const auto& c : r.conflicts) denied.insert(c.object.Key());
  if (!out.revertWhat.empty())
    Tell({}, out.revertWhat + " did not go through: " +
                 (r.reason == "lock"                ? "someone took one of its objects"
                  : r.reason == "stale_before_hash" ? "someone changed one of its objects at the same time"
                                                    : r.reason + (r.message.empty() ? "" : " (" + r.message + ")")));
  else if (r.reason != "lock" && r.reason != "stale_before_hash")
    Tell({}, "The server rejected a change (" + r.reason + (r.message.empty() ? "" : ": " + r.message) + ")");
  Revert(what, denied, project_.ReadAll());
  if (r.reason == "stale_before_hash") StartSync();  // we missed something: catch up
}

// ---------------------------------------------------------------------------
// History, collab undo/redo, restore (§9)
// ---------------------------------------------------------------------------

void SyncEngine::RequestHistory(int64_t beforeSeq) {
  historyRequestId_ = client_.NextRequestId();
  client_.SendText(proto::MakeHistoryRequest(historyRequestId_, beforeSeq, timing_.historyPage));
}

void SyncEngine::LoadOlderHistory() {
  if (phase_ == Phase::Offline || !historyRequestId_.empty() || !history_.More()) return;
  RequestHistory(history_.OldestSeq());
}

void SyncEngine::RecordHistory(const proto::Transaction& tx) { history_.Add(tx); }

std::optional<SyncEngine::RevertKind> SyncEngine::RevertInProgress() const {
  if (!revert_) return std::nullopt;
  return revert_->kind;
}

std::optional<std::string> SyncEngine::NextUndoLabel() const {
  if (const history::Step* s = history_.NextUndo(client_.UserId())) return s->label;
  return std::nullopt;
}

std::optional<std::string> SyncEngine::NextRedoLabel() const {
  if (const history::Step* s = history_.NextRedo(client_.UserId())) return s->label;
  return std::nullopt;
}

void SyncEngine::Undo() { StartRevert(RevertKind::Undo, -1, {}); }
void SyncEngine::Redo() { StartRevert(RevertKind::Redo, -1, {}); }
void SyncEngine::RestoreTo(int64_t seq, const std::string& label) { StartRevert(RevertKind::Restore, seq, label); }

namespace {

std::string Quoted(const std::string& label) { return label.empty() ? "your last change" : "\"" + label + "\""; }

}  // namespace

void SyncEngine::StartRevert(RevertKind kind, int64_t restoreSeq, const std::string& label) {
  const char* verb = kind == RevertKind::Undo ? "undo" : kind == RevertKind::Redo ? "redo" : "restore";
  if (phase_ != Phase::Ready) {
    Tell({}, std::string("Cannot ") + verb + " now: not in sync with the session.");
    return;
  }
  if (revert_) {
    Tell({}, std::string("Cannot ") + verb + " yet: the previous undo, redo or restore is still running.");
    return;
  }
  PendingRevert r;
  r.kind = kind;
  r.deadline = clock_() + timing_.revertTimeout;
  if (kind == RevertKind::Restore) {
    r.restoreSeq = restoreSeq;
    r.label = label;
    r.what = "Restoring the project";
    r.stateRequestId = client_.NextRequestId();
    client_.SendText(proto::MakeStateRequest(r.stateRequestId, restoreSeq));
  }
  revert_ = std::move(r);
  // Changes not sent yet come first (Ctrl+Z right after an edit undoes that edit).
  dirty_ = true;
  lastChange_ = -1e9;
}

void SyncEngine::FailRevert(const std::string& why) {
  if (!revert_) return;
  const std::string what = !revert_->what.empty()                ? revert_->what
                           : revert_->kind == RevertKind::Undo ? "Undo"
                           : revert_->kind == RevertKind::Redo ? "Redo"
                                                               : "Restoring the project";
  Tell({}, what + " did not go through: " + why + ".");
  revert_.reset();
}

void SyncEngine::StepRevert(double now) {
  PendingRevert& r = *revert_;
  if (now > r.deadline) {
    FailRevert(r.stateRequestId.empty() ? "it took too long" : "the server did not answer");
    return;
  }
  if (!r.stateRequestId.empty()) return;  // restore: waiting for the state at that point
  // Own changes first: they are part of the history the undo works on.
  if (outgoing_ || !lockWait_.empty() || dirty_) return;
  if (!r.planned) {
    if (!PlanRevert(r)) {
      revert_.reset();
      return;
    }
    r.planned = true;
  }
  if (auto why = CheckRevert(r)) {
    FailRevert(*why);
    return;
  }
  if (!RevertStates(r)) return;

  // Locks: every object must be ours. Someone else holding one ends it; free ones are taken.
  std::vector<ObjectRef> tracks, globals;
  bool waiting = false;
  for (const auto& p : r.ops) {
    const auto holder = client_.LockHolder(p.ref);
    if (holder && *holder != client_.UserId()) {
      FailRevert(client_.UserName(*holder) + " is editing " + project_.DisplayName(p.ref));
      return;
    }
    if (holder) continue;
    waiting = true;
    if (!client_.IsLockPending(p.ref)) (IsTrack(p.ref) ? tracks : globals).push_back(p.ref);
  }
  if (!tracks.empty()) client_.RequestLocks(tracks, 0, true, true);
  if (!globals.empty()) client_.RequestLocks(globals, 2000, true, true);  // implicit lock (§7)
  if (waiting) return;

  SubmitRevert(r);
  revert_.reset();
}

bool SyncEngine::PlanRevert(PendingRevert& r) {
  const std::string me = client_.UserId();
  const bool undo = r.kind == RevertKind::Undo;
  const history::Step* step = undo ? history_.NextUndo(me) : history_.NextRedo(me);
  if (!step) {
    if (undo)
      Tell({}, history_.More() ? "Nothing to undo in the loaded history (load older entries in the history window)."
                               : "Nothing to undo.");
    else
      Tell({}, "Nothing to redo.");
    return false;
  }
  r.what = std::string(undo ? "Undo of " : "Redo of ") + Quoted(step->label);
  r.label = proto::TruncateLabel((undo ? "Undo: " : "Redo: ") + (step->label.empty() ? std::string("edit") : step->label));
  for (const auto& so : step->objects) {
    Planned p{so.object, undo ? so.after : so.before, undo ? so.before : so.after, undo ? so.lastOpId : so.undoOpId};
    if (!p.target && !IsTrack(p.ref)) {
      Tell({}, "Cannot undo sharing the project with the session.");
      return false;
    }
    if (p.revertsOpId.empty()) {  // cannot happen for a step on the redo stack
      Tell({}, "Cannot redo " + Quoted(step->label) + ".");
      return false;
    }
    r.ops.push_back(std::move(p));
  }
  return true;
}

void SyncEngine::PlanRestore(PendingRevert& r, const proto::Snapshot& at) {
  r.stateRequestId.clear();
  std::map<std::string, std::pair<ObjectRef, std::optional<std::string>>> target;  // key -> (ref, hash)
  for (const auto& o : at.objects) target[o.object.Key()] = {o.object, o.hash};
  for (const auto& [key, o] : objs_)
    if (o.serverHash && !target.count(key)) target[key] = {o.ref, std::nullopt};
  for (const auto& [key, t] : target) {
    if (render::IsRender(t.first)) continue;  // follows the tracks by itself (re-rendered)
    const ObjInfo* o = FindObj(key);
    const auto cur = o ? o->serverHash : std::nullopt;
    if (cur == t.second) continue;
    if (!t.second && !IsTrack(t.first)) continue;  // global objects always exist
    r.ops.push_back({t.first, cur, t.second, {}});
  }
  if (r.ops.empty()) {
    Tell({}, "The project is already in that state.");
    revert_.reset();
    return;
  }
  r.label = proto::TruncateLabel("Restore to #" + std::to_string(r.restoreSeq) +
                                 (r.label.empty() ? std::string() : " (" + r.label + ")"));
  r.planned = true;
}

// The objects must still be as the undo expects: nobody changed them since (including
// changes that arrived but are not applied yet, e.g. held back during playback).
std::optional<std::string> SyncEngine::CheckRevert(const PendingRevert& r) const {
  const auto pending = PendingAuthors();
  for (const auto& p : r.ops) {
    const std::string key = p.ref.Key();
    std::optional<std::string> who;
    if (auto it = pending.find(key); it != pending.end()) {
      who = it->second;
    } else {
      const ObjInfo* o = FindObj(key);
      if ((o ? o->serverHash : std::nullopt) == p.expect) continue;
      who = history_.LastAuthor(p.ref);
    }
    const std::string name = who && !who->empty() ? (*who == client_.UserId() ? "you" : client_.UserName(*who))
                                                   : "someone";
    return name + " changed " + project_.DisplayName(p.ref) + " since";
  }
  return std::nullopt;
}

// Fetches the target states. True once all are here.
bool SyncEngine::RevertStates(PendingRevert& r) {
  bool ok = true;
  std::optional<std::map<std::string, LocalObject>> local;
  const double now = clock_();
  for (const auto& p : r.ops) {
    if (!p.target || r.states.count(*p.target)) continue;
    const std::string& h = *p.target;
    if (auto it = fetched_.find(h); it != fetched_.end()) {
      r.states[h] = it->second;
      continue;
    }
    bool found = false;
    for (const auto& [key, o] : objs_)
      if (o.serverHash == h && o.serverState) {
        r.states[h] = *o.serverState;
        found = true;
        break;
      }
    if (!found) {
      if (!local) local = project_.ReadAll();
      for (const auto& [key, lo] : *local)
        if (Sha256Hex(lo.state) == h) {
          r.states[h] = lo.state;
          found = true;
          break;
        }
    }
    if (found) continue;
    ok = false;
    if (fetching_.count(h)) continue;
    if (auto it = retryFetch_.find(h); it != retryFetch_.end() && now < it->second) continue;
    fetching_.insert(h);
    blobs_.Fetch(h);
  }
  return ok;
}

// Applies the target states locally, then sends them (like a local edit; a reject reverts
// them to the server's states).
void SyncEngine::SubmitRevert(PendingRevert& r) {
  const char* kind = r.kind == RevertKind::Undo ? "undo" : r.kind == RevertKind::Redo ? "redo" : "restore";
  Outgoing out;
  out.txId = proto::NewUuid();
  out.label = r.label;
  out.revertWhat = r.what;
  std::vector<Change> changes;
  for (const auto& p : r.ops) {
    proto::Op op;
    op.opId = proto::NewUuid();
    op.kind = kind;
    op.object = p.ref;
    op.beforeHash = p.expect;
    op.afterHash = p.target;
    if (p.target) {
      op.afterState = r.states.at(*p.target);
      op.mediaRefs = MediaHashes(*op.afterState);
    }
    if (!p.revertsOpId.empty()) op.revertsOpId = p.revertsOpId;
    changes.push_back({p.ref, op.afterState});
    out.ops.push_back(std::move(op));
  }
  ApplyAndRecord(changes, project_.ReadAll());
  Submit(std::move(out));
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

SyncEngine::ObjInfo& SyncEngine::Obj(const ObjectRef& ref) {
  ObjInfo& o = objs_[ref.Key()];
  o.ref = ref;
  return o;
}

const SyncEngine::ObjInfo* SyncEngine::FindObj(const std::string& key) const {
  auto it = objs_.find(key);
  return it == objs_.end() ? nullptr : &it->second;
}

void SyncEngine::Tell(const ObjectRef& o, const std::string& text) {
  client_.AddNotice(reacollab::Notice{clock_(), o, {}, text});
}

size_t SyncEngine::PendingIncoming() const { return incoming_.size() + held_.size(); }

size_t SyncEngine::PendingChanges() const { return PendingAuthors().size(); }

bool SyncEngine::Busy() const { return outgoing_.has_value() || !lockWait_.empty(); }

std::string SyncEngine::StatusText() const {
  switch (phase_) {
    case Phase::Offline: return {};
    case Phase::Syncing:
      return fetching_.empty() ? "Syncing with the server…"
                               : "Syncing with the server (" + std::to_string(fetching_.size()) + " downloads)…";
    case Phase::WaitingForHost: return "Waiting for the host to share the project…";
    case Phase::Ready:
      if (revert_)
        return revert_->kind == RevertKind::Undo   ? "Undoing…"
               : revert_->kind == RevertKind::Redo ? "Redoing…"
                                                   : "Restoring…";
      if (!incoming_.empty() && Deferring() && !catchUp_) {
        const size_t n = PendingChanges();
        return std::to_string(n) + (n == 1 ? " change waits" : " changes wait") + " for playback to stop";
      }
      if (!incoming_.empty()) return "Applying changes…";
      if (const size_t n = MediaUploads(); n > 0 && outgoing_ && !outgoing_->sent)
        return "Uploading media (" + std::to_string(n) + (n == 1 ? " file)…" : " files)…");
      if (Busy()) return "Sending changes…";
      if (!downloading_.empty())
        return "Downloading media (" + std::to_string(downloading_.size()) +
               (downloading_.size() == 1 ? " file)…" : " files)…");
      return "In sync";
  }
  return {};
}

}  // namespace reacollab
