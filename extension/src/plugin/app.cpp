#include "plugin/app.h"

#include <chrono>

#include <nlohmann/json.hpp>

#include "core/url.h"
#include "core/version.h"
#include "plugin/control_surface.h"
#include "plugin/script_api.h"
#include "reaper_api.h"
#include "ui/session_window.h"

namespace reacollab::plugin {

namespace {

constexpr const char* kExtSection = "ReaCollab";
constexpr const char* kShowWindowId = "REACOLLAB_SHOW_WINDOW";
constexpr const char* kShowWindowName = "ReaCollab: Show window";
constexpr double kProjectPollInterval = 0.25;  // safety net in addition to control surface events

std::unique_ptr<App> g_app;
custom_action_register_t g_showWindowAction{0, kShowWindowId, kShowWindowName, nullptr};
int g_showWindowCmd = 0;

void OnTimerThunk() {
  if (g_app) g_app->OnTimer();
}

bool OnAction(KbdSectionInfo* sec, int command, int, int, int, HWND) {
  if (sec && sec->uniqueID != 0) return false;  // main section only
  if (g_app && g_showWindowCmd != 0 && command == g_showWindowCmd) {
    g_app->ToggleWindow();
    return true;
  }
  return false;
}

std::string ExtState(const char* key) {
  const char* v = GetExtState(kExtSection, key);
  return v ? v : "";
}

}  // namespace

double MonotonicSeconds() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

void Settings::Load() {
  server = ExtState("server");
  session = ExtState("session");
  userName = ExtState("user_name");
  create = ExtState("create") == "1";
  deferMode = ParseDeferMode(ExtState("defer_mode")).value_or(SyncEngine::DeferMode::Always);
  mediaFolder = ExtState("media_folder");
  if (mediaFolder.empty()) mediaFolder = std::string(GetResourcePath()) + "/ReaCollab";
  if (server.empty()) server = "localhost:8740";
}

void Settings::Save() const {
  SetExtState(kExtSection, "server", server.c_str(), true);
  SetExtState(kExtSection, "session", session.c_str(), true);
  SetExtState(kExtSection, "user_name", userName.c_str(), true);
  SetExtState(kExtSection, "create", create ? "1" : "0", true);
  SetExtState(kExtSection, "media_folder", mediaFolder.c_str(), true);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

App::App()
    : client_(transport_, MonotonicSeconds),
      project_(media_),
      engine_(client_, project_, blobs_, MonotonicSeconds) {
  client_.SetListener(&engine_);
  engine_.SetMedia(&media_);
}

App::~App() = default;

App* App::Instance() { return g_app.get(); }

bool App::Create(reaper_plugin_info_t* rec) {
  g_app = std::make_unique<App>();
  g_app->GetFunc = rec->GetFunc;
  g_app->settings_.Load();
  g_app->engine_.SetDeferMode(g_app->settings_.deferMode);
  g_app->window_ = std::make_unique<ui::SessionWindow>(*g_app);
  if (!g_app->Register(rec)) {
    Destroy();
    return false;
  }
  return true;
}

void App::Destroy() {
  if (!g_app) return;
  g_app->Unregister();
  g_app->client_.Disconnect();
  g_app.reset();  // joins network threads
}

bool App::Register(reaper_plugin_info_t* rec) {
  g_showWindowCmd = rec->Register("custom_action", &g_showWindowAction);
  if (g_showWindowCmd == 0) return false;
  rec->Register("hookcommand2", reinterpret_cast<void*>(&OnAction));
  rec->Register("timer", reinterpret_cast<void*>(&OnTimerThunk));
  surface_ = std::make_unique<ControlSurface>(*this);
  rec->Register("csurf_inst", surface_.get());
  RegisterScriptApi(rec->Register);
  return true;
}

void App::Unregister() {
  UnregisterScriptApi(plugin_register);
  if (surface_) plugin_register("-csurf_inst", surface_.get());
  plugin_register("-timer", reinterpret_cast<void*>(&OnTimerThunk));
  plugin_register("-hookcommand2", reinterpret_cast<void*>(&OnAction));
  if (g_showWindowCmd != 0) {
    plugin_register("-custom_action", &g_showWindowAction);
    g_showWindowCmd = 0;
  }
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------

void App::OnTimer() {
  // Nothing may throw into REAPER's timer.
  try {
    Tick();
  } catch (const std::exception& e) {
    ReportError(e.what());
  } catch (...) {
    ReportError("unknown error");
  }
}

void App::ReportError(const char* what) {
  const double now = MonotonicSeconds();
  if (now - lastErrorReport_ < 10) return;  // don't flood the console
  lastErrorReport_ = now;
  ShowConsoleMsg((std::string("ReaCollab: internal error: ") + what + "\n").c_str());
}

void App::Tick() {
  const double now = MonotonicSeconds();
  transport_.Poll(client_);
  if (client_.Token() != blobToken_) {
    blobToken_ = client_.Token();
    blobs_.Configure(httpBase_, blobToken_);
    media_.Configure(httpBase_, blobToken_, settings_.session);
  }
  blobs_.Poll(engine_);
  media_.Poll(engine_);
  SyncProjectState(now);
  const int play = GetPlayState();  // &1 playing, &2 paused, &4 recording
  engine_.SetTransport((play & 1) && !(play & 2), (play & 4) != 0);
  media_.SetHashingAllowed((play & 4) == 0);  // recorded files are still being written
  client_.Tick();
  engine_.Tick();
  window_->Frame();
}

void App::SyncProjectState(double now) {
  if (!projectDirty_ && now - lastProjectPoll_ < kProjectPollInterval) {
    // Cursor and transport are cheap to read and the client deduplicates.
    client_.SetPresence({PlayState(), EditCursor(), {}});
    return;
  }
  projectDirty_ = false;
  lastProjectPoll_ = now;
  tracks_ = ListTracks();
  client_.SetSelectedTracks(SelectedTrackGuids());
  client_.SetPresence({PlayState(), EditCursor(), {}});
}

void App::ToggleWindow() { window_->Toggle(); }

std::string App::Connect(const Settings& s) {
  const auto url = NormalizeServerUrl(s.server);
  if (!url) return "Enter the server address, e.g. homeserver:8740";
  if (s.session.empty()) return "Enter a session name";
  if (s.userName.empty()) return "Enter your name";
  if (s.password.empty()) return "Enter the session password";
  if (s.mediaFolder.empty()) return "Choose a folder for media files";

  settings_ = s;
  settings_.Save();

  ConnectParams p;
  p.url = url->ws;
  p.session = s.session;
  p.userName = s.userName;
  p.password = s.password;
  p.create = s.create;
  p.clientVersion = std::string(Version());
  p.reaperVersion = GetAppVersion();
  projectDirty_ = true;
  httpBase_ = url->http;
  blobs_.Configure(httpBase_, client_.Token());
  media_.SetRoot(s.mediaFolder);
  media_.Configure(httpBase_, client_.Token(), s.session);
  client_.Connect(p);
  return "";
}

void App::Disconnect() { client_.Disconnect(); }

void App::SetDeferMode(SyncEngine::DeferMode m) {
  settings_.deferMode = m;
  engine_.SetDeferMode(m);
  SetExtState(kExtSection, "defer_mode", ToString(m), true);
}

// ---------------------------------------------------------------------------
// Views
// ---------------------------------------------------------------------------

std::vector<TrackRow> App::TrackRows() const {
  std::vector<TrackRow> rows;
  rows.reserve(tracks_.size());
  for (const auto& t : tracks_) {
    TrackRow r{t};
    const auto ref = proto::ObjectRef::Track(t.guid);
    if (auto h = client_.LockHolder(ref)) r.holderId = *h;
    r.mine = client_.HoldsLock(ref);
    r.pending = client_.IsLockPending(ref);
    rows.push_back(std::move(r));
  }
  return rows;
}

std::string App::TrackName(const std::string& guid) const {
  for (const auto& t : tracks_)
    if (t.guid == guid) return std::to_string(t.index) + " " + t.name;
  return guid;
}

std::string App::StatusJson() const {
  using nlohmann::json;
  json j;
  j["state"] = ToString(client_.State());
  j["status"] = client_.Status();
  j["session"] = client_.Session();
  j["user_id"] = client_.UserId();
  j["seq"] = engine_.Seq();
  j["sync"] = {{"phase", ToString(engine_.GetPhase())},
               {"status", engine_.StatusText()},
               {"pending_incoming", engine_.PendingIncoming()},
               {"pending_changes", engine_.PendingChanges()},
               {"deferring", engine_.Deferring()},
               {"defer_mode", ToString(engine_.GetDeferMode())},
               {"busy", engine_.Busy()}};
  const auto mp = media_.Progress();
  j["media"] = {{"folder", media_.Root()},
                {"uploads", mp.uploads},
                {"downloads", mp.downloads},
                {"hashing", mp.hashing},
                {"current", mp.current},
                {"current_upload", mp.currentUpload},
                {"current_done", mp.currentDone},
                {"current_total", mp.currentTotal}};
  json users = json::array();
  for (const auto& u : client_.Users())
    users.push_back({{"id", u.id}, {"name", u.name}, {"color", u.color}, {"online", u.online}});
  j["users"] = users;
  json locks = json::array();
  for (const auto& l : client_.Locks())
    locks.push_back({{"type", l.object.type}, {"id", l.object.id}, {"holder", l.holder},
                     {"holder_name", client_.UserName(l.holder)}});
  j["locks"] = locks;
  json notices = json::array();
  for (const auto& n : client_.Notices())
    notices.push_back({{"object", n.object.id}, {"holder_name", n.holderName}, {"text", n.text}});
  j["notices"] = notices;
  return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

}  // namespace reacollab::plugin
