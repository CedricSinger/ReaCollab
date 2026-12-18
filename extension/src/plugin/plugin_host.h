#pragma once

// PluginHost for REAPER (ARCHITECTURE.md §12): this machine's plug-ins (EnumInstalledFX), their
// files, packing, installing and rescanning. Disk work runs on a worker thread; its results
// reach PluginSync on the main thread through Poll().

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "core/plugin_sync.h"
#include "net/media_library.h"
#include "net/plugin_files.h"

namespace reacollab::plugin {

// Where installed plug-ins go when nothing else is set: per-user folders REAPER scans by
// default ("" when there is none for the format here).
std::string DefaultInstallFolder(const std::string& format);
// Plug-in formats packages can be installed for.
const std::vector<std::string>& InstallFormats();

class ReaperPluginHost : public PluginHost {
 public:
  using Tell = std::function<void(const std::string&)>;
  ReaperPluginHost(net::MediaLibrary& media, Tell tell);

  void SetSync(PluginSync* sync) { sync_ = sync; }
  void SetTargets(net::InstallTargets t) { targets_ = std::move(t); }
  const net::InstallTargets& Targets() const { return targets_; }

  // Reads the installed plug-ins again; the manifest goes to PluginSync when ready.
  void RefreshManifest();
  bool Busy() const { return worker_.Busy(); }
  void Poll() { worker_.Poll(); }

  // PluginHost
  std::vector<PackItem> PluginFiles(const proto::PluginEntry& e) override;
  void Pack(const std::string& job, const PackJob& j) override;
  void UploadPackage(const std::string& hash, const std::string& path) override;
  void DownloadPackage(const std::string& hash) override;
  void Install(const std::string& job, const std::string& path, const proto::PluginPackage& p) override;
  void RemovePackage(const std::string& path) override;
  void Rescan(const proto::PluginEntry& plugin) override;
  void ReloadTracksUsing(const proto::PluginEntry& plugin) override;
  void SetReload(std::function<void(const proto::PluginEntry&)> f) { reload_ = std::move(f); }

 private:
  std::vector<std::string> SearchFolders() const;
  std::string EffectsDir() const;

  net::MediaLibrary& media_;
  Tell tell_;
  PluginSync* sync_ = nullptr;
  net::InstallTargets targets_;
  std::function<void(const proto::PluginEntry&)> reload_;
  std::map<std::string, std::string> index_;  // lower-case file name -> path
  net::Worker worker_;                         // last: joined first
};

}  // namespace reacollab::plugin
