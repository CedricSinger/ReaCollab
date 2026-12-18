#pragma once

// Object sync (ARCHITECTURE.md §5–§8): detects local changes, turns them into
// transactions, applies other users' transactions (held back during playback), and
// reverts changes to objects someone else holds. Independent of REAPER: the project is accessed through
// `Project`, blobs through `BlobTransfer`. Everything runs on one thread.
//
// Per object the engine remembers the server's version (hash and text) and
// `localBase`: the hash of the local state that corresponds to it. A local state is
// a change when its hash differs from localBase. After applying a remote state the
// engine reads the object back, because REAPER does not always return exactly the
// chunk it was given.

#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/history.h"
#include "core/media.h"
#include "core/protocol.h"
#include "core/session_client.h"

namespace reacollab {

struct LocalObject {
  proto::ObjectRef object;
  std::string state;        // normalized
  bool incomplete = false;  // references media that is still being hashed: not ready to send
};

struct Change {
  proto::ObjectRef object;
  std::optional<std::string> state;  // nullopt: delete (tracks only)
};

// The local project, accessed on the main thread.
class Project {
 public:
  virtual ~Project() = default;
  virtual int ChangeCount() = 0;
  // Normalized states of all local objects (tracklist, master, tempo, markers, every
  // track), keyed by ObjectRef::Key().
  virtual std::map<std::string, LocalObject> ReadAll() = 0;
  // Applies the changes at once. A tracklist change is applied first: listed tracks are
  // created (empty) when missing and put in that order; local tracks it does not list are
  // kept after the listed ones. Deleting a track needs an explicit change.
  virtual void Apply(const std::vector<Change>& changes) = 0;
  // Human-readable name, e.g. `track 2 "Bass"`.
  virtual std::string DisplayName(const proto::ObjectRef& o) = 0;
  // Description of the latest local action (REAPER's undo description), used as the label
  // of the next transaction. Best effort; may be empty.
  virtual std::string UndoLabel() { return {}; }
  // Problems the last Apply() ran into (e.g. a plugin did not take a rewritten file path);
  // reported as notices. Clears the list.
  virtual std::vector<std::pair<proto::ObjectRef, std::string>> TakeWarnings() { return {}; }
};

// HTTP blob access. Results come back through SyncEngine::OnBlobFetched / OnBlobStored.
class BlobTransfer {
 public:
  virtual ~BlobTransfer() = default;
  virtual void Fetch(const std::string& hash) = 0;
  virtual void Store(const std::string& hash, const std::string& data) = 0;
};

// Media files (§11). Results come back through SyncEngine::OnMediaUploaded / OnMediaReady.
class MediaTransfer {
 public:
  virtual ~MediaTransfer() = default;
  // Makes sure the server has the file (uploads it unless the server has it already).
  virtual void Upload(const std::string& hash) = 0;
  // Gets a local copy. States referencing it are applied without waiting (the item shows
  // as offline); the engine applies them again once the file is there.
  virtual void Download(const media::Ref& ref) = 0;
  // A file registered for a plugin (§12.4): stored in the plugin data folder instead.
  virtual void DownloadPluginFile(const media::Ref& ref) { Download(ref); }
  virtual bool HasLocal(const std::string& hash) = 0;
};

class SyncEngine : public SessionListener {
 public:
  using Clock = std::function<double()>;

  enum class Phase {
    Offline,         // not connected
    Syncing,         // catching up with the server
    WaitingForHost,  // the session has no project yet and we are not the host
    Ready,
  };

  // When incoming changes are held back (§8).
  enum class DeferMode {
    Always,         // while playing or recording
    RecordingOnly,  // while recording
    Never,
  };

  struct Timing {
    double debounce = 0.15;     // wait this long after the last local change
    double retryDelay = 2;      // failed blob transfers
    double rescanInterval = 3;  // full check even without a change count increment
    size_t inlineLimit = 16u << 20;  // larger states are uploaded before the submit
    double mediaWait = 0.5;          // look again while media is being hashed
    double revertTimeout = 15;       // undo/redo/restore gives up after this long
    int historyPage = 200;           // transactions per history.request
  };

  enum class RevertKind { Undo, Redo, Restore };

  SyncEngine(SessionClient& client, Project& project, BlobTransfer& blobs, Clock clock);
  SyncEngine(SessionClient& client, Project& project, BlobTransfer& blobs, Clock clock, Timing timing);

  void Tick();
  void SetTransport(bool playing, bool recording);
  void SetDeferMode(DeferMode m) { deferMode_ = m; }
  DeferMode GetDeferMode() const { return deferMode_; }
  void OnBlobFetched(const std::string& hash, std::optional<std::string> data);
  void OnBlobStored(const std::string& hash, bool ok);

  // Without media support (nullptr) paths stay as they are and nothing is transferred.
  void SetMedia(MediaTransfer* media) { media_ = media; }
  // Called with the local states each time the engine reads the project to find changes
  // (e.g. to see which plugins the project uses).
  void SetStatesObserver(std::function<void(const std::map<std::string, LocalObject>&)> f) {
    statesObserver_ = std::move(f);
  }
  void OnMediaUploaded(const std::string& hash, bool ok);
  void OnMediaReady(const std::string& hash);
  size_t MediaUploads() const;               // files the next transaction waits for
  size_t MediaDownloads() const { return downloading_.size(); }

  Phase GetPhase() const { return phase_; }
  int64_t Seq() const { return seq_; }
  size_t PendingIncoming() const;
  // Incoming changes are being held back right now (playback, recording).
  bool Deferring() const;
  // Objects with incoming changes that are not applied yet.
  size_t PendingChanges() const;
  bool Busy() const;  // something is on its way to the server
  std::string StatusText() const;

  // Shared history and collab undo/redo (§9). Each runs asynchronously: unsent local
  // changes are sent first, then the objects are checked, their states fetched and their
  // locks taken. Refusals and failures are reported as notices.
  const history::Mirror& History() const { return history_; }
  void Undo();
  void Redo();
  // Puts every object back to its state right after `seq`. Needs every changed object to be
  // free (or held by us). `label` describes that point for the history.
  void RestoreTo(int64_t seq, const std::string& label);
  void LoadOlderHistory();
  bool HistoryLoading() const { return !historyRequestId_.empty(); }
  std::optional<RevertKind> RevertInProgress() const;
  // Labels of what Undo / Redo would revert now (nullopt: nothing).
  std::optional<std::string> NextUndoLabel() const;
  std::optional<std::string> NextRedoLabel() const;

  // Objects as the server has them (remote rendering reads tracks, tempo and renders).
  struct ServerObject {
    proto::ObjectRef ref;
    std::string hash;
    std::string state;
  };
  std::vector<ServerObject> ServerObjects() const;
  // The local object is as last applied or sent (no local edit since), and no change of it
  // is on its way in either direction.
  bool Clean(const proto::ObjectRef& o) const;

  // SessionListener
  void OnSessionStarted() override;
  void OnConnectionLost() override;
  void OnSessionEnded() override;
  void OnSessionMessage(const proto::Incoming& in) override;
  void OnLocksChanged() override;

 private:
  struct ObjInfo {
    proto::ObjectRef ref;
    std::optional<std::string> serverHash;
    std::optional<std::string> serverState;
    std::optional<std::string> localBase;
  };

  struct Incoming {
    proto::Transaction tx;
    bool snapshot = false;  // replaces everything: objects not listed do not exist
    int64_t seq = 0;        // snapshot: the server's seq; merged: highest seq it covers
    bool prepared = false;  // snapshot: local states matched against the hashes
    bool merged = false;    // several transactions coalesced (only the latest op per object)
    std::map<std::string, std::string> authors{};  // merged: object key -> author of its op
  };

  struct Outgoing {
    std::string txId;
    std::string label;
    std::string requestId;
    std::string revertWhat;  // undo/redo/restore: "Undo of …" for messages; empty otherwise
    std::vector<proto::Op> ops;  // afterState always set (for our records)
    std::set<std::string> uploads;       // state hashes still being uploaded
    std::set<std::string> mediaUploads;  // media hashes still being uploaded
    bool sent = false;
  };

  // One object of an undo/redo/restore: expected current hash and the hash to go to.
  struct Planned {
    proto::ObjectRef ref;
    std::optional<std::string> expect;
    std::optional<std::string> target;
    std::string revertsOpId;  // undo/redo
  };

  struct PendingRevert {
    RevertKind kind = RevertKind::Undo;
    std::string label;  // of the transaction
    std::string what;   // for messages
    double deadline = 0;
    int64_t restoreSeq = -1;
    std::string stateRequestId;  // restore: waiting for state.result
    bool planned = false;
    std::vector<Planned> ops;
    std::map<std::string, std::string> states;  // hash -> state
  };

  void Reset();
  void StartSync();
  void RequestHistory(int64_t beforeSeq);
  void RecordHistory(const proto::Transaction& tx);
  void StartRevert(RevertKind kind, int64_t restoreSeq, const std::string& label);
  void StepRevert(double now);
  bool PlanRevert(PendingRevert& r);
  void PlanRestore(PendingRevert& r, const proto::Snapshot& at);
  std::optional<std::string> CheckRevert(const PendingRevert& r) const;
  bool RevertStates(PendingRevert& r);
  void SubmitRevert(PendingRevert& r);
  void FailRevert(const std::string& why);
  void HandleSyncResponse(const proto::Incoming& in);
  void HandleAck(const proto::OpAck& ack);
  void HandleReject(const proto::OpReject& r);

  void ProcessIncoming();
  void Coalesce();
  bool Applied(const Incoming& in, const proto::Op& op) const;
  bool HoldsPendingObject() const;
  std::map<std::string, std::string> PendingAuthors() const;  // object key -> author
  void AdvanceSeq();
  bool StatesAvailable(Incoming& in);
  void ApplyIncoming(size_t count);
  void Detect();
  void Revert(const std::map<std::string, proto::ObjectRef>& what, const std::set<std::string>& denied,
              const std::map<std::string, LocalObject>& local);
  std::set<std::string> RevertClosure(std::set<std::string> start, const std::set<std::string>& changed,
                                      const std::map<std::string, LocalObject>& local) const;
  void Submit(Outgoing out);
  void SendOutgoing();
  bool SendsInline(const std::string& state) const;
  void ApplyAndRecord(std::vector<Change> changes, const std::map<std::string, LocalObject>& before);
  void FetchMedia(const std::vector<Change>& applied);
  void RefreshMedia();
  bool ServerHasProject() const;
  ObjInfo& Obj(const proto::ObjectRef& ref);
  const ObjInfo* FindObj(const std::string& key) const;
  void Tell(const proto::ObjectRef& o, const std::string& text);

  SessionClient& client_;
  Project& project_;
  BlobTransfer& blobs_;
  Clock clock_;
  Timing timing_;

  Phase phase_ = Phase::Offline;
  std::string sessionKey_;
  int64_t seq_ = -1;  // every seq up to here is applied; -1 = nothing yet
  std::set<int64_t> ownSeqs_;  // our acked seqs above seq_ (others' may still be on their way)
  std::map<std::string, ObjInfo> objs_;
  std::map<std::string, std::string> lastLocal_;  // object key -> hash of the last read local state

  std::string syncRequestId_;
  bool syncAnswered_ = false;
  bool strictNext_ = false;  // next applied transaction replaces the project (first join)
  std::deque<Incoming> incoming_;
  std::vector<Incoming> held_;  // broadcasts that arrived before the sync answer
  std::map<std::string, std::string> fetched_;  // hash -> state, until applied
  std::set<std::string> fetching_;
  std::map<std::string, double> retryFetch_;  // hash -> time

  std::optional<Outgoing> outgoing_;
  bool outgoingFromEarlierConnection_ = false;
  std::map<std::string, proto::ObjectRef> lockWait_;  // locks we wait for
  bool dirty_ = true;
  double lastChange_ = -1e9;
  double lastScan_ = -1e9;
  double holdUntil_ = 0;  // back off after failures
  int lastCount_ = -1;
  bool unreadEdits_ = false;  // the change count moved since the last Detect

  MediaTransfer* media_ = nullptr;
  std::function<void(const std::map<std::string, LocalObject>&)> statesObserver_;
  std::set<std::string> mediaOnServer_;  // hashes the server is known to have
  std::set<std::string> downloading_;
  std::set<std::string> refresh_;  // object keys to apply again: their media arrived

  history::Mirror history_;
  std::string historyRequestId_;
  bool historyLoaded_ = false;  // the newest page arrived (this connection or before)
  std::optional<PendingRevert> revert_;

  DeferMode deferMode_ = DeferMode::Always;
  bool playing_ = false;
  bool recording_ = false;
  bool catchUp_ = false;  // apply held-back changes now (a local edit needs them)
};

const char* ToString(SyncEngine::Phase p);
const char* ToString(SyncEngine::DeferMode m);
std::optional<SyncEngine::DeferMode> ParseDeferMode(const std::string& s);

}  // namespace reacollab
