#pragma once

// Plugin files on disk (ARCHITECTURE.md §12): finding a plugin's files and version, packing
// them into a package, installing a package. File system only, no REAPER API; the heavy work
// runs on a Worker thread.

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/plugin_sync.h"
#include "core/protocol.h"

namespace reacollab::net {

inline constexpr const char* kPackageInfo = "reacollab-package.json";

// Plugin files and bundles below these folders: lower-case file name -> path. Bundles
// (.vst3, .component, ... folders) are not entered.
std::map<std::string, std::string> IndexPluginFolders(const std::vector<std::string>& dirs);

// Where a manifest entry's plugin is on this machine ("" if not found). JSFX are looked up in
// REAPER's Effects folder.
std::string ResolvePluginPath(const proto::PluginEntry& e, const std::map<std::string, std::string>& index,
                              const std::string& effectsDir);

// JSFX files below REAPER's Effects folder (files with a "desc:" line; .jsfx-inc libraries are
// skipped). ident and file are the '/'-separated path below the folder, as REAPER names JSFX.
// REAPER before 7.42 cannot re-read its JSFX list, so a JSFX installed while it runs is only
// found this way.
std::vector<proto::PluginEntry> FindJsEffects(const std::string& effectsDir);

// Version from a bundle's moduleinfo.json (VST3) or Info.plist (macOS); "" when unknown.
std::string ReadPluginVersion(const std::string& path);

// What to pack for a plugin at `path`: the file or bundle; for JSFX the file (named by its
// path below the Effects folder) and the files it imports.
std::vector<PackItem> PluginItems(const proto::PluginEntry& e, const std::string& path, const std::string& effectsDir);

// Packs into <workDir>/<job>.zip. Layout: reacollab-package.json, plugin/<item>, extra/<name>.
std::optional<Packed> PackPlugin(const PackJob& j, const std::string& workDir, const std::string& job, std::string& error);

struct InstallTargets {
  std::map<std::string, std::string> folders;  // format -> folder; "JS": REAPER's Effects folder
  std::string extrasFolder;                    // extra files go to <extrasFolder>/<plugin name>/
  uint64_t maxUnpacked = 0;
};

// Installs a package: refuses anything outside the target folders and anything that would
// replace an existing plugin (an identical JSFX file is fine). `message` says where it went,
// or why it failed.
bool InstallPackage(const std::string& zipPath, const proto::PluginPackage& p, const InstallTargets& t,
                    std::string& message);

// Runs tasks one after another on its own thread; each task returns a continuation that Poll()
// runs on the main thread.
class Worker {
 public:
  using Done = std::function<void()>;
  Worker();
  ~Worker();
  Worker(const Worker&) = delete;
  Worker& operator=(const Worker&) = delete;

  void Run(std::function<Done()> task);
  void Poll();
  bool Busy() const;

 private:
  void Loop();
  mutable std::mutex mu_;
  std::condition_variable cv_;
  bool stop_ = false;
  size_t running_ = 0;
  std::deque<std::function<Done()>> tasks_;
  std::vector<Done> done_;
  std::thread thread_;
};

}  // namespace reacollab::net
