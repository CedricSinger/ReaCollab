#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/session_client.h"
#include "core/sync_engine.h"
#include "net/blob_client.h"
#include "net/ws_transport.h"
#include "plugin/project.h"
#include "plugin/reaper_project.h"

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
  std::string mediaFolder;  // downloads and the hash cache
  SyncEngine::DeferMode deferMode = SyncEngine::DeferMode::Always;  // saved on change

  void Load();
  void Save() const;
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

  Settings settings_;
  net::WsTransport transport_;
  SessionClient client_;
  net::MediaLibrary media_;  // before project_ and engine_, which use it
  ReaperProject project_;
  net::BlobClient blobs_;
  SyncEngine engine_;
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
