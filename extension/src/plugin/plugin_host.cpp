#include "plugin/plugin_host.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <set>

#include "core/plugins.h"
#include "net/fs_util.h"
#include "reaper_api.h"

namespace reacollab::plugin {

namespace fs = std::filesystem;

namespace {

// UTF-8, like every path here (a user name with umlauts is part of LOCALAPPDATA).
std::string Env(const char* name) {
#ifdef _WIN32
  const std::wstring wname(name, name + std::char_traits<char>::length(name));
  const DWORD n = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
  if (n == 0) return {};
  std::wstring w(n, L'\0');
  const DWORD got = GetEnvironmentVariableW(wname.c_str(), w.data(), n);
  w.resize(got);
  const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
  std::string out(size_t(len > 0 ? len : 0), '\0');
  if (len > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), out.data(), len, nullptr, nullptr);
  return out;
#else
  const char* v = std::getenv(name);
  return v ? v : "";
#endif
}

std::string Join(const std::string& a, const std::string& b) {
  if (a.empty()) return {};
  return net::U8(net::P(a) / net::P(b));
}

std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::vector<std::string> SplitPaths(const std::string& s) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= s.size()) {
    size_t end = s.find(';', start);
    if (end == std::string::npos) end = s.size();
    std::string p = s.substr(start, end - start);
    while (!p.empty() && p.front() == ' ') p.erase(p.begin());
    while (!p.empty() && p.back() == ' ') p.pop_back();
    if (!p.empty()) out.push_back(p);
    start = end + 1;
  }
  return out;
}

// The action that scans plug-in folders for new plug-ins, found by its name (0: none).
int FindRescanAction() {
  KbdSectionInfo* main = SectionFromUniqueID(0);
  if (!main) return 0;
  for (int i = 0;; ++i) {
    const char* name = nullptr;
    const int cmd = kbd_enumerateActions(main, i, &name);
    if (cmd == 0) break;
    const std::string n = Lower(name ? name : "");
    if (n.find("scan for new plug") != std::string::npos && n.find("clear") == std::string::npos) return cmd;
  }
  return 0;
}

}  // namespace

const std::vector<std::string>& InstallFormats() {
  static const std::vector<std::string> kFormats = {"VST3", "CLAP", "VST", "AU", "LV2"};
  return kFormats;
}

std::string DefaultInstallFolder(const std::string& format) {
#ifdef _WIN32
  const std::string local = Env("LOCALAPPDATA");
  if (format == "VST3") return Join(local, "Programs\\Common\\VST3");
  if (format == "CLAP") return Join(local, "Programs\\Common\\CLAP");
  if (format == "VST") return Join(GetResourcePath(), "UserPlugins\\FX");
  if (format == "LV2") return Join(Env("APPDATA"), "LV2");
#elif defined(__APPLE__)
  const std::string plugIns = Join(Env("HOME"), "Library/Audio/Plug-Ins");
  if (format == "VST3") return Join(plugIns, "VST3");
  if (format == "CLAP") return Join(plugIns, "CLAP");
  if (format == "VST") return Join(plugIns, "VST");
  if (format == "AU") return Join(plugIns, "Components");
  if (format == "LV2") return Join(plugIns, "LV2");
#else
  const std::string home = Env("HOME");
  if (format == "VST3") return Join(home, ".vst3");
  if (format == "CLAP") return Join(home, ".clap");
  if (format == "VST") return Join(home, ".vst");
  if (format == "LV2") return Join(home, ".lv2");
#endif
  return {};
}

ReaperPluginHost::ReaperPluginHost(net::MediaLibrary& media, Tell tell) : media_(media), tell_(std::move(tell)) {}

std::string ReaperPluginHost::EffectsDir() const { return Join(GetResourcePath(), "Effects"); }

// Folders that may hold plug-ins: REAPER's VST and CLAP paths, the usual system and user
// folders, and our install folders.
std::vector<std::string> ReaperPluginHost::SearchFolders() const {
  std::vector<std::string> out;
  char buf[8192];
  for (const char* key : {"vstpath64", "vstpath", "vstpath_arm64", "clap_path", "clap_path64", "lv2path"}) {
    buf[0] = 0;
    if (get_config_var_string(key, buf, int(sizeof buf)))
      for (auto& p : SplitPaths(buf)) out.push_back(p);
  }
  for (const auto& f : InstallFormats()) out.push_back(DefaultInstallFolder(f));
  for (const auto& [format, folder] : targets_.folders) out.push_back(folder);
#ifdef _WIN32
  const std::string common = Env("COMMONPROGRAMFILES");
  out.push_back(Join(common, "VST3"));
  out.push_back(Join(common, "CLAP"));
#elif defined(__APPLE__)
  for (const char* sub : {"VST", "VST3", "CLAP", "Components", "LV2"}) out.push_back(std::string("/Library/Audio/Plug-Ins/") + sub);
#else
  for (const char* p : {"/usr/lib/vst3", "/usr/local/lib/vst3", "/usr/lib/clap", "/usr/local/lib/clap", "/usr/lib/vst",
                        "/usr/local/lib/vst", "/usr/lib/lv2", "/usr/local/lib/lv2"})
    out.push_back(p);
#endif
  std::set<std::string> seen;
  std::vector<std::string> unique;
  for (auto& p : out)
    if (!p.empty() && seen.insert(p).second) unique.push_back(p);
  return unique;
}

void ReaperPluginHost::RefreshManifest() {
  // REAPER's list on the main thread; folders and versions on the worker.
  std::vector<proto::PluginEntry> entries;
  for (int i = 0; i < 100000; ++i) {
    const char* name = nullptr;
    const char* ident = nullptr;
    if (!EnumInstalledFX(i, &name, &ident)) break;
    if (!name) continue;
    proto::PluginEntry e = plugins::EntryFromInstalled(name, ident ? ident : "");
    if (e.format.empty() || e.name.empty()) continue;
    entries.push_back(std::move(e));
  }
  const auto folders = SearchFolders();
  const std::string effects = EffectsDir();
  worker_.Run([this, entries = std::move(entries), folders, effects]() mutable -> net::Worker::Done {
    auto index = net::IndexPluginFolders(folders);
    for (auto& e : entries)
      if (e.format != "JS")
        if (const std::string path = net::ResolvePluginPath(e, index, effects); !path.empty())
          e.version = net::ReadPluginVersion(path);
    // JSFX REAPER has not listed yet (installed while it runs; REAPER < 7.42 cannot re-read them).
    std::set<std::string> js;
    for (const auto& e : entries)
      if (e.format == "JS") js.insert(plugins::JsKey(e.ident.empty() ? e.file : e.ident));
    for (auto& e : net::FindJsEffects(effects))
      if (js.insert(plugins::JsKey(e.ident)).second) entries.push_back(std::move(e));
    return [this, index = std::move(index), entries = std::move(entries)]() mutable {
      index_ = std::move(index);
      proto::UserManifest m;
      m.platform = plugins::Platform();
      m.arch = plugins::Arch();
      m.plugins = std::move(entries);
      if (sync_) sync_->SetLocalManifest(std::move(m));
    };
  });
}

std::vector<PackItem> ReaperPluginHost::PluginFiles(const proto::PluginEntry& e) {
  const std::string effects = EffectsDir();
  return net::PluginItems(e, net::ResolvePluginPath(e, index_, effects), effects);
}

void ReaperPluginHost::Pack(const std::string& job, const PackJob& j) {
  const std::string dir = media_.PackageFolder();
  worker_.Run([this, job, j, dir]() -> net::Worker::Done {
    std::string error;
    std::optional<Packed> p;
    if (dir.empty()) error = "no media folder is set";
    else p = net::PackPlugin(j, dir, job, error);
    return [this, job, p = std::move(p), error] {
      if (sync_) sync_->OnPacked(job, p, error);
    };
  });
}

void ReaperPluginHost::UploadPackage(const std::string& hash, const std::string& path) { media_.UploadPackage(hash, path); }

void ReaperPluginHost::DownloadPackage(const std::string& hash) { media_.DownloadPackage(hash); }

void ReaperPluginHost::Install(const std::string& job, const std::string& path, const proto::PluginPackage& p) {
  net::InstallTargets t = targets_;
  if (t.folders["JS"].empty()) t.folders["JS"] = EffectsDir();
  worker_.Run([this, job, path, p, t]() -> net::Worker::Done {
    std::string message;
    const bool ok = net::InstallPackage(path, p, t, message);
    return [this, job, ok, message] {
      if (sync_) sync_->OnInstalled(job, ok, message);
    };
  });
}

void ReaperPluginHost::RemovePackage(const std::string& path) {
  if (path.empty()) return;
  std::error_code ec;
  fs::remove(net::P(path), ec);
}

void ReaperPluginHost::ReloadTracksUsing(const proto::PluginEntry& plugin) {
  if (reload_) reload_(plugin);
}

void ReaperPluginHost::Rescan(const proto::PluginEntry& plugin) {
  const char* name = nullptr;
  const char* ident = nullptr;
  EnumInstalledFX(-1, &name, &ident);  // re-reads JSFX (REAPER 7.42+); older ones: see RefreshManifest
  if (plugin.format == "JS") {
    // REAPER loads a JSFX from its file; no plug-in scan needed.
  } else if (const int cmd = FindRescanAction()) Main_OnCommand(cmd, 0);
  else if (tell_)
    tell_("REAPER has to scan for the new plug-in: Options > Preferences > Plug-ins > VST/CLAP > Re-scan.");
  RefreshManifest();
}

}  // namespace reacollab::plugin
