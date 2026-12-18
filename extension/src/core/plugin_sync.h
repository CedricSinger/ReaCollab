#pragma once

// Plugins in a session (ARCHITECTURE.md §12): manifests, plugins the project uses that are
// missing here (and who has them), version differences, and the user-initiated transfer of a
// plugin from one participant to another:
//
//   requester                      server                     owner
//   Request()  -- plugin.request -->        -- plugin.request -->  (asked; the owner decides)
//                                                                   Send(): pack, upload
//              <-- plugin.offer ---         <-- plugin.offer ----
//   Accept(): download, install, rescan
//              -- plugin.received ->  (package deleted) -- plugin.received -->
//
// Either side can end a request with plugin.decline. Nothing is sent or installed without
// the user's action. Side effects (files, uploads, rescans) go through PluginHost; its
// results come back through the On* methods. Main thread only.

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/plugins.h"
#include "core/protocol.h"
#include "core/session_client.h"
#include "core/sync_engine.h"

namespace reacollab {

struct PackItem {
  std::string path;  // absolute: a file or a folder (bundle)
  std::string name;  // where it goes in the package, '/'-separated ("Foo.vst3", "Saike/x.jsfx")
};

struct PackJob {
  proto::PluginEntry plugin;
  std::vector<PackItem> items;      // the plugin itself
  std::vector<std::string> extras;  // files or folders the owner added (presets, data)
  uint64_t maxSize = 0;             // refuse when the package would be larger
};

struct Packed {
  std::string hash;
  uint64_t size = 0;
  std::string path;  // local package file
};

class PluginHost {
 public:
  virtual ~PluginHost() = default;
  // Owner: what makes up the plugin on this machine (empty: not found).
  virtual std::vector<PackItem> PluginFiles(const proto::PluginEntry& e) = 0;
  virtual void Pack(const std::string& job, const PackJob& j) = 0;                     // -> OnPacked
  virtual void UploadPackage(const std::string& hash, const std::string& path) = 0;    // -> OnPackageUploaded
  virtual void DownloadPackage(const std::string& hash) = 0;                           // -> OnPackageDownloaded
  virtual void Install(const std::string& job, const std::string& path, const proto::PluginPackage& p) = 0;  // -> OnInstalled
  virtual void RemovePackage(const std::string& path) = 0;
  // After installing `plugin`: make REAPER see it and build the manifest again.
  virtual void Rescan(const proto::PluginEntry& plugin) = 0;
  // After an install: load the plugin on the tracks that use it (REAPER keeps an FX that was
  // missing offline until its track is set again).
  virtual void ReloadTracksUsing(const proto::PluginEntry& /*plugin*/) {}
};

enum class TransferState {
  // We asked for a plugin.
  Waiting,      // for the owner
  Offered,      // a package is ready: Accept() or Discard()
  Downloading,
  Installing,
  Installed,
  // Someone asked us.
  Asked,      // Send() or Decline()
  Packing,
  Uploading,
  Sent,       // offered; waiting for the requester
  Received,   // the requester installed it
  // Both.
  Declined,
  Failed,
};

const char* ToString(TransferState s);

// Still under way (not installed, failed, declined or done).
bool TransferActive(TransferState s);

// "512 bytes", "40 KB", "3.2 MB", "1.5 GB".
std::string FormatSize(uint64_t bytes);

struct Transfer {
  std::string id;     // request id
  bool mine = false;  // we asked
  std::string peer;   // user id of the other side
  proto::PluginEntry plugin;
  proto::PluginPackage package;
  std::string packagePath;         // local package file
  std::vector<std::string> files;  // owner: what would be sent
  TransferState state = TransferState::Waiting;
  std::string message;             // reason, error or where it was installed
  double time = 0;                 // last change
};

struct PluginOwner {
  std::string userId;
  bool online = false;
  std::string incompatible;  // why it cannot be used here; empty when it can
  proto::PluginEntry entry;  // their manifest entry
};

struct MissingPlugin {
  plugins::FxUse fx;
  std::vector<std::string> tracks;  // GUIDs of the tracks that use it
  std::vector<PluginOwner> owners;
};

struct VersionWarning {
  plugins::FxUse fx;
  std::string mine;
  std::vector<std::pair<std::string, std::string>> others;  // user id, version
  std::vector<std::string> tracks;
};

class PluginSync : public SessionListener {
 public:
  using Clock = std::function<double()>;

  PluginSync(SessionClient& client, PluginHost& host, Clock clock);

  // This machine's plugins; sent to the session now and on every connect.
  void SetLocalManifest(proto::UserManifest m);
  bool HasManifest() const { return hasManifest_; }
  const proto::UserManifest& LocalManifest() const { return local_; }
  // The project's states as the sync engine read them (only tracks are looked at).
  void SetProjectStates(const std::map<std::string, LocalObject>& states);
  void SetMaxPackageSize(uint64_t bytes) { maxSize_ = bytes; }
  uint64_t MaxPackageSize() const { return maxSize_; }

  std::vector<MissingPlugin> Missing() const;
  std::vector<VersionWarning> VersionWarnings() const;
  const std::vector<Transfer>& Transfers() const { return transfers_; }
  const Transfer* FindTransfer(const std::string& id) const;

  // Requester. Returns the request id ("" when refused; a notice says why).
  std::string Request(const plugins::FxUse& fx, const std::string& owner);
  void Accept(const std::string& id);
  void Discard(const std::string& id);
  // Owner.
  void Send(const std::string& id, const std::vector<std::string>& extras);
  void Decline(const std::string& id, const std::string& reason);
  // Removes a finished entry from the list.
  void Dismiss(const std::string& id);

  // PluginHost results.
  void OnPacked(const std::string& job, std::optional<Packed> p, const std::string& error);
  void OnPackageUploaded(const std::string& hash, bool ok);
  void OnPackageDownloaded(const std::string& hash, std::optional<std::string> path);
  void OnInstalled(const std::string& job, bool ok, const std::string& message);

  // SessionListener
  void OnSessionStarted() override;
  void OnSessionEnded() override;
  void OnSessionMessage(const proto::Incoming& in) override;

 private:
  Transfer* Find(const std::string& id);
  void Set(Transfer& t, TransferState s, std::string message = {});
  void Fail(Transfer& t, const std::string& why);
  void SendManifest();
  std::string Name(const std::string& userId) const { return client_.UserName(userId); }
  void Tell(const std::string& text);

  SessionClient& client_;
  PluginHost& host_;
  Clock clock_;
  proto::UserManifest local_;
  bool hasManifest_ = false;
  uint64_t maxSize_ = 2ull << 30;
  std::map<std::string, std::vector<plugins::FxUse>> fxByTrack_;  // track GUID -> FX
  std::map<std::string, std::string> stateHashes_;                // track GUID -> parsed state hash
  std::vector<Transfer> transfers_;
  std::map<std::string, std::string> messageIds_;  // our message id -> transfer id (error replies)
};

}  // namespace reacollab
