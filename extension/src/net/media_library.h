#pragma once

// Media files on this machine (ARCHITECTURE.md §11): which local file has which content
// (SHA-256), uploads to and downloads from the server's blob store. No REAPER API.
//
// Hashing runs on its own thread; results are cached (also on disk, so files are not hashed
// again after a restart). Transfers run one after another on a second thread, streamed from
// and to the files and resumable: uploads go up in pieces (PUT with Content-Range), downloads
// continue a ".part" file with a Range request. Results reach the sync engine on the main
// thread through Poll().

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/media.h"
#include "core/plugin_sync.h"
#include "core/sync_engine.h"

namespace reacollab::net {

struct MediaProgress {
  size_t uploads = 0;    // queued or running
  size_t downloads = 0;  // queued or running
  size_t hashing = 0;
  std::string current;  // file name of the running transfer
  bool currentUpload = false;
  uint64_t currentDone = 0;
  uint64_t currentTotal = 0;
};

class MediaLibrary : public MediaTransfer {
 public:
  MediaLibrary();
  ~MediaLibrary() override;
  MediaLibrary(const MediaLibrary&) = delete;
  MediaLibrary& operator=(const MediaLibrary&) = delete;

  // Main thread. Folder for downloads and the hash cache.
  void SetRoot(const std::string& root);
  const std::string& Root() const { return root_; }
  // Downloads go to <root>/<session>/media/<hash>/<file name>. A new session drops queued
  // transfers of the old one.
  void Configure(const std::string& httpBase, const std::string& token, const std::string& session);
  // Files registered for plugins (§12.4) are downloaded to <folder>/<hash>/<file name>;
  // empty: the session's media folder.
  void SetPluginDataRoot(const std::string& folder);
  // Files that are still being written (recording) must not be hashed yet.
  void SetHashingAllowed(bool allowed) { hashingAllowed_ = allowed; }

  // Normalization: the reference for a media file. nullopt with pending=false: no such file
  // (or unreadable), the path stays as it is; pending=true: being hashed, ask again later.
  std::optional<media::Ref> RefForPath(const std::string& path, bool& pending);
  // Denormalization: a local file with this content, or where its download goes.
  std::string LocalPath(const media::Ref& ref);
  // The same for a plugin data file: a local file with this content, or its download path in
  // the plugin data folder.
  std::string PluginDataPath(const media::Ref& ref);

  // MediaTransfer
  void Upload(const std::string& hash) override;
  void Download(const media::Ref& ref) override;
  void DownloadPluginFile(const media::Ref& ref) override;
  bool HasLocal(const std::string& hash) override;

  // Plugin packages (§12.3), stored under /packages on the server and in <root>/packages here.
  void UploadPackage(const std::string& hash, const std::string& path);
  void DownloadPackage(const std::string& hash);
  std::string PackageFolder() const;

  void Poll(SyncEngine& engine);
  void PollPackages(PluginSync& plugins);
  MediaProgress Progress() const;

  // Tests: smaller upload pieces.
  void SetPieceSize(uint64_t bytes) { pieceSize_ = bytes; }

 private:
  struct Entry {
    uint64_t size = 0;
    int64_t mtime = 0;
    std::string hash;  // empty: could not be read
  };
  enum class Kind { Media, PluginFile, Package };
  struct Job {
    bool upload = true;
    std::string hash;
    std::string fileName;  // download
    Kind kind = Kind::Media;
    std::string path;  // package upload: the file
    double retryAt = 0;
    double backoff = 0;
    uint64_t generation = 0;
  };
  struct Result {
    bool upload = true;
    std::string hash;
    bool ok = false;
    std::string path;  // package download
  };
  enum class Outcome { Done, Failed, Retry };

  void HashLoop();
  void TransferLoop();
  Outcome RunUpload(const Job& job);
  Outcome RunDownload(const Job& job);
  std::string DownloadPathLocked(const media::Ref& ref) const;
  std::string DestLocked(const Job& job) const;
  void Enqueue(Job job);
  static std::string QueueKey(const Job& job);
  static Job MakeJob(bool upload, std::string hash, std::string fileName = {}, Kind kind = Kind::Media,
                     std::string path = {});
  bool HasLocalLocked(const std::string& hash) const;
  void AddEntryLocked(const std::string& path, const Entry& e);
  void LoadCache();

  std::string root_;  // main thread only (copied into sessionDir_)
  std::atomic<bool> hashingAllowed_{true};
  std::atomic<uint64_t> pieceSize_{32ull << 20};

  mutable std::mutex mu_;
  std::condition_variable hashCv_, transferCv_;
  std::atomic<bool> stop_{false};
  std::string cacheFile_;
  std::string httpBase_, token_, sessionDir_, pluginDataRoot_, packageDir_;
  uint64_t generation_ = 0;  // bumped by Configure with a new session
  std::map<std::string, Entry> byPath_;
  std::map<std::string, std::string> byHash_;  // hash -> local file
  std::deque<std::string> hashQueue_;
  std::set<std::string> hashPending_;
  std::deque<Job> jobs_;
  std::set<std::string> queuedDownloads_, queuedUploads_;
  std::vector<Result> results_, packageResults_;
  MediaProgress current_;  // current*, under mu_
  std::atomic<bool>* cancelRunning_ = nullptr;  // the running request's cancel flag

  std::thread hasher_, transfer_;
};

}  // namespace reacollab::net
