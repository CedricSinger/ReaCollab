#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/fxfiles.h"
#include "core/plugin_sync.h"
#include "core/render_sync.h"
#include "core/session_client.h"
#include "core/sync_engine.h"
#include "net/blob_client.h"
#include "net/ws_transport.h"
#include "plugin/fx_access.h"
#include "plugin/plugin_host.h"
#include "plugin/project.h"
#include "plugin/reaper_project.h"
#include "plugin/render_host.h"

struct reaper_plugin_info_t;

namespace reacollab::ui {
class SessionWindow;
}

namespace reacollab::plugin {

class ControlSurface;

// Connection settings shown in the session window (persisted except the password).
struct Settings {
  std::string server;
  std::string session;
  std::string userName;
  std::string password;
  bool create = false;
  std::string createPassword;  // the server's REACOLLAB_CREATE_PASSWORD, if it sets one (not persisted)
  std::string mediaFolder;  // downloads and the hash cache
  // Plug-ins (§12): files registered for plug-ins go to the plugin data folder; packages are
  // installed into installFolders (format -> folder) unless larger than maxPackageMB.
  std::string pluginDataFolder;
  std::map<std::string, std::string> installFolders;
  int maxPackageMB = 2048;
  SyncEngine::DeferMode deferMode = SyncEngine::DeferMode::Always;  // saved on change

  void Load();
  void Save() const;
};

// The FX of the selected track, for the "Plugin files" part of the plugins window.
struct FxFileRow {
  fx::Info fx;
  bool readable = false;  // paths in its state can be found and replaced
  std::vector<fxfiles::Entry> files;
};
struct TrackFxView {
  std::string trackGuid;
  std::string trackName;
  std::vector<FxFileRow> rows;
};

// One row of the track table in the UI.
struct TrackRow {
  TrackInfo track;
  std::string holderId;  // "" = free
  bool mine = false;
  bool pending = false;
};

// The extension's main object. Lives from load to unload; everything runs on
// REAPER's main thread (timer callback, actions, control surface callbacks).
class App {
 public:
  App();
  ~App();

  static App* Instance();
  static bool Create(reaper_plugin_info_t* rec);
  static void Destroy();

  void OnTimer();
  void ToggleWindow();
  void ToggleHistory();
  void TogglePlugins();
  // Actions "ReaCollab: Undo/Redo": collab undo in a session, REAPER's undo otherwise.
  void Undo();
  void Redo();
  void RestoreTo(int64_t seq, const std::string& label);
  void LoadOlderHistory();
  bool InSession() const;
  void MarkProjectDirty() { projectDirty_ = true; }

  // Returns an error message, or "" when the connection attempt started.
  std::string Connect(const Settings& s);
  void Disconnect();
  void SetDeferMode(SyncEngine::DeferMode m);

  // Plug-ins (§12).
  PluginSync& Plugins() { return plugins_; }
  ReaperPluginHost& PluginHost() { return pluginHost_; }
  // Remote rendering (§12.5).
  const RenderSync& Renders() const { return renders_; }
  // Shows the disclaimer once (a modal dialog: not inside an ImGui frame). False: declined.
  bool ConfirmPluginDisclaimer();
  void ApplyPluginSettings();  // after the settings changed
  std::optional<TrackFxView> SelectedTrackFx() const;
  std::vector<std::string> FxFileCandidates(const std::string& trackGuid, const std::string& fxGuid) const;
  // Registers a file for an FX once it is hashed; removes a registration.
  void AddFxFile(const std::string& trackGuid, const std::string& fxGuid, const std::string& path);
  void RemoveFxFile(const std::string& trackGuid, const std::string& fxGuid, const std::string& path);

  SessionClient& Client() { return client_; }
  const SyncEngine& Sync() const { return engine_; }
  const net::MediaLibrary& Media() const { return media_; }
  Settings& GetSettings() { return settings_; }
  std::vector<TrackRow> TrackRows() const;
  std::string StatusJson() const;
  std::string TrackName(const std::string& guid) const;
  // "Track 2 \"Bass\"", "Tempo map", … (from the cached track list; cheap).
  std::string ObjectName(const proto::ObjectRef& o) const;

  void* (*GetFunc)(const char*) = nullptr;

 private:
  bool Register(reaper_plugin_info_t* rec);
  void Unregister();
  void SyncProjectState(double now);
  void Tick();
  void ReportError(const char* what);
  void ProcessPendingFxFiles();
  void Tell(const std::string& text);

  Settings settings_;
  net::WsTransport transport_;
  SessionClient client_;
  net::MediaLibrary media_;  // before project_ and engine_, which use it
  ReaperProject project_;
  net::BlobClient blobs_;
  SyncEngine engine_;
  ReaperPluginHost pluginHost_;
  PluginSync plugins_;
  EngineRenderContext renderContext_;
  ReaperRenderHost renderHost_;
  RenderSync renders_;
  struct PendingFxFile {
    std::string trackGuid, fxGuid, path;
  };
  std::vector<PendingFxFile> pendingFxFiles_;
  std::string httpBase_;
  std::string blobToken_;
  std::unique_ptr<ControlSurface> surface_;
  std::unique_ptr<ui::SessionWindow> window_;

  bool projectDirty_ = true;
  double lastProjectPoll_ = 0;
  std::vector<TrackInfo> tracks_;
  double lastErrorReport_ = -1e9;
};

double MonotonicSeconds();

}  // namespace reacollab::plugin
