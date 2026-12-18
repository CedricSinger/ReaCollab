#include "plugin/app.h"

#include <algorithm>
#include <chrono>

#include <nlohmann/json.hpp>

#include "core/media.h"
#include "core/url.h"
#include "core/version.h"
#include "plugin/control_surface.h"
#include "plugin/script_api.h"
#include "reaper_api.h"
#include "ui/session_window.h"

namespace reacollab::plugin {

namespace {

constexpr const char* kExtSection = "ReaCollab";
constexpr double kProjectPollInterval = 0.25;  // safety net in addition to control surface events

std::unique_ptr<App> g_app;

// Actions in the main section. Ids are stable: users bind shortcuts to them (Ctrl+Z / Cmd+Z
// to ReaCollab: Undo, see README).
struct Action {
  custom_action_register_t reg;
  void (App::*run)();
  int cmd = 0;
};
Action g_actions[] = {
    {{0, "REACOLLAB_SHOW_WINDOW", "ReaCollab: Show window", nullptr}, &App::ToggleWindow},
    {{0, "REACOLLAB_SHOW_HISTORY", "ReaCollab: Show history", nullptr}, &App::ToggleHistory},
    {{0, "REACOLLAB_SHOW_PLUGINS", "ReaCollab: Show plugins", nullptr}, &App::TogglePlugins},
    {{0, "REACOLLAB_UNDO", "ReaCollab: Undo", nullptr}, &App::Undo},
    {{0, "REACOLLAB_REDO", "ReaCollab: Redo", nullptr}, &App::Redo},
};

void OnTimerThunk() {
  if (g_app) g_app->OnTimer();
}

bool OnAction(KbdSectionInfo* sec, int command, int, int, int, HWND) {
  if (sec && sec->uniqueID != 0) return false;  // main section only
  if (!g_app || command == 0) return false;
  for (auto& a : g_actions)
    if (a.cmd == command) {
      try {
        ((*g_app).*a.run)();
      } catch (...) {
        // never throw into REAPER
      }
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
  pluginDataFolder = ExtState("plugin_data_folder");
  if (pluginDataFolder.empty()) pluginDataFolder = mediaFolder + "/plugin-data";
  for (const auto& f : InstallFormats()) {
    std::string v = ExtState(("install_" + f).c_str());
    installFolders[f] = v.empty() ? DefaultInstallFolder(f) : v;
  }
  if (const std::string mb = ExtState("max_package_mb"); !mb.empty()) {
    try {
      maxPackageMB = std::max(1, std::stoi(mb));
    } catch (...) {
    }
  }
}

void Settings::Save() const {
  SetExtState(kExtSection, "server", server.c_str(), true);
  SetExtState(kExtSection, "session", session.c_str(), true);
  SetExtState(kExtSection, "user_name", userName.c_str(), true);
  SetExtState(kExtSection, "create", create ? "1" : "0", true);
  SetExtState(kExtSection, "media_folder", mediaFolder.c_str(), true);
  SetExtState(kExtSection, "plugin_data_folder", pluginDataFolder.c_str(), true);
  for (const auto& [format, folder] : installFolders)
    SetExtState(kExtSection, ("install_" + format).c_str(), folder.c_str(), true);
  SetExtState(kExtSection, "max_package_mb", std::to_string(maxPackageMB).c_str(), true);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

App::App()
    : client_(transport_, MonotonicSeconds),
      project_(media_),
      engine_(client_, project_, blobs_, MonotonicSeconds),
      pluginHost_(media_, [this](const std::string& t) { Tell(t); }),
      plugins_(client_, pluginHost_, MonotonicSeconds),
      renderContext_(client_, engine_, plugins_),
      renderHost_(project_, media_, [this](const std::string& t) { Tell(t); }),
      renders_(renderContext_, renderHost_, MonotonicSeconds) {
  client_.SetListener(&engine_);
  client_.AddListener(&plugins_);
  engine_.SetMedia(&media_);
  engine_.SetStatesObserver([this](const std::map<std::string, LocalObject>& s) { plugins_.SetProjectStates(s); });
  pluginHost_.SetSync(&plugins_);
  pluginHost_.SetReload([this](const proto::PluginEntry& p) { project_.ReloadTracksUsing(p); });
  renderHost_.SetSync(&renders_);
}

void App::Tell(const std::string& text) { client_.AddNotice(Notice{MonotonicSeconds(), {}, {}, text}); }

App::~App() = default;

App* App::Instance() { return g_app.get(); }

bool App::Create(reaper_plugin_info_t* rec) {
  g_app = std::make_unique<App>();
  g_app->GetFunc = rec->GetFunc;
  g_app->settings_.Load();
  g_app->engine_.SetDeferMode(g_app->settings_.deferMode);
  g_app->ApplyPluginSettings();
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
  for (auto& a : g_actions) {
    a.cmd = rec->Register("custom_action", &a.reg);
    if (a.cmd == 0) return false;
  }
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
  for (auto& a : g_actions)
    if (a.cmd != 0) {
      plugin_register("-custom_action", &a.reg);
      a.cmd = 0;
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
  media_.PollPackages(plugins_);
  pluginHost_.Poll();
  ProcessPendingFxFiles();
  SyncProjectState(now);
  const int play = GetPlayState();  // &1 playing, &2 paused, &4 recording
  engine_.SetTransport((play & 1) && !(play & 2), (play & 4) != 0);
  media_.SetHashingAllowed((play & 4) == 0);  // recorded files are still being written
  client_.Tick();
  engine_.Tick();
  renders_.SetTransport((play & 1) != 0, (play & 4) != 0);
  renders_.SetUserId(client_.UserId());
  renders_.Tick();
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
void App::ToggleHistory() { window_->ToggleHistory(); }
void App::TogglePlugins() { window_->TogglePlugins(); }

bool App::InSession() const {
  const ConnState s = client_.State();
  return s != ConnState::Disconnected && s != ConnState::Failed;
}

// In a session, REAPER's own undo would only be detected as a new change (and reverted on
// tracks someone else holds), so ReaCollab undoes through the shared history. Outside of a
// session these actions are plain REAPER undo/redo.
void App::Undo() {
  if (InSession()) engine_.Undo();
  else Undo_DoUndo2(nullptr);
}

void App::Redo() {
  if (InSession()) engine_.Redo();
  else Undo_DoRedo2(nullptr);
}

void App::RestoreTo(int64_t seq, const std::string& label) { engine_.RestoreTo(seq, label); }
void App::LoadOlderHistory() { engine_.LoadOlderHistory(); }

std::string App::ObjectName(const proto::ObjectRef& o) const {
  if (o.type == "track") {
    for (const auto& t : tracks_)
      if (t.guid == o.id) return "Track " + std::to_string(t.index) + (t.name.empty() ? "" : " \"" + t.name + "\"");
    return "deleted track";
  }
  if (o.type == "master") return "Master";
  if (o.type == "tracklist") return "Track list";
  if (o.type == "tempo") return "Tempo map";
  if (o.type == "markers") return "Markers";
  if (o.type == "project") return "Project settings";
  if (o.type == "render") {
    for (const auto& t : tracks_)
      if (t.guid == o.id) return "Rendered audio of track " + std::to_string(t.index);
    return "Rendered audio";
  }
  return o.Key();
}

std::string App::Connect(const Settings& s) {
  const auto url = NormalizeServerUrl(s.server);
  if (!url) return "Enter the server address, e.g. homeserver:8740";
  // IXWebSocket is built without TLS for now (CMakeLists.txt): say so instead of failing later.
  if (url->ws.rfind("wss://", 0) == 0)
    return "Encrypted connections (wss://, https://) are not supported yet. Use ws:// over Tailscale or another VPN.";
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
  if (s.create) p.createPassword = s.createPassword;
  p.clientVersion = std::string(Version());
  p.reaperVersion = GetAppVersion();
  projectDirty_ = true;
  httpBase_ = url->http;
  blobs_.Configure(httpBase_, client_.Token());
  media_.SetRoot(s.mediaFolder);
  media_.Configure(httpBase_, client_.Token(), s.session);
  ApplyPluginSettings();
  if (!plugins_.HasManifest() && !pluginHost_.Busy()) pluginHost_.RefreshManifest();
  client_.Connect(p);
  return "";
}

void App::Disconnect() {
  client_.Disconnect();
  renderHost_.RemoveProxies();  // the real tracks play again (without their missing plug-ins)
}

void App::SetDeferMode(SyncEngine::DeferMode m) {
  settings_.deferMode = m;
  engine_.SetDeferMode(m);
  SetExtState(kExtSection, "defer_mode", ToString(m), true);
}

// ---------------------------------------------------------------------------
// Plug-ins (§12)
// ---------------------------------------------------------------------------

bool App::ConfirmPluginDisclaimer() {
  if (ExtState("plugin_disclaimer") == "1") return true;
  const char* msg =
      "Plug-ins are software by third parties.\n\n"
      "- Only send plug-ins you may pass on: free or open-source ones, or ones whose license allows it. "
      "Commercial plug-ins usually need a license of their own on every machine.\n"
      "- Only install plug-ins from people you trust: a plug-in runs with your rights on your computer.\n"
      "- ReaCollab checks neither licenses nor what a plug-in does. Existing plug-ins are never replaced.\n\n"
      "Continue?";
  if (ShowMessageBox(msg, "ReaCollab: Plug-ins", 1 /* OK, Cancel */) != 1) return false;
  SetExtState(kExtSection, "plugin_disclaimer", "1", true);
  return true;
}

void App::ApplyPluginSettings() {
  net::InstallTargets t;
  t.folders = settings_.installFolders;
  t.extrasFolder = settings_.pluginDataFolder.empty() ? std::string() : settings_.pluginDataFolder + "/Extras";
  t.maxUnpacked = uint64_t(settings_.maxPackageMB) << 20;
  pluginHost_.SetTargets(std::move(t));
  plugins_.SetMaxPackageSize(uint64_t(settings_.maxPackageMB) << 20);
  media_.SetPluginDataRoot(settings_.pluginDataFolder);
}

std::optional<TrackFxView> App::SelectedTrackFx() const {
  MediaTrack* tr = GetSelectedTrack(nullptr, 0);
  if (!tr) return std::nullopt;
  TrackFxView v;
  v.trackGuid = fx::TrackGuid(tr);
  v.trackName = TrackName(v.trackGuid);
  const auto files = fxfiles::Parse(fx::Registrations(tr));
  for (auto& info : fx::List(tr)) {
    FxFileRow row;
    row.readable = fx::Readable(info);
    for (const auto& f : files)
      if (f.fx == info.guid) row.files.push_back(f);
    row.fx = std::move(info);
    v.rows.push_back(std::move(row));
  }
  return v;
}

std::vector<std::string> App::FxFileCandidates(const std::string& trackGuid, const std::string& fxGuid) const {
  MediaTrack* tr = fx::TrackByGuid(trackGuid);
  const auto f = fx::Find(tr, fxGuid);
  return f ? fx::Paths(tr, *f) : std::vector<std::string>{};
}

void App::AddFxFile(const std::string& trackGuid, const std::string& fxGuid, const std::string& path) {
  for (const auto& p : pendingFxFiles_)
    if (p.trackGuid == trackGuid && p.fxGuid == fxGuid && p.path == path) return;
  pendingFxFiles_.push_back({trackGuid, fxGuid, path});
  ProcessPendingFxFiles();
}

void App::RemoveFxFile(const std::string& trackGuid, const std::string& fxGuid, const std::string& path) {
  MediaTrack* tr = fx::TrackByGuid(trackGuid);
  if (!tr) return;
  auto entries = fxfiles::Parse(fx::Registrations(tr));
  std::erase_if(entries, [&](const fxfiles::Entry& e) { return e.fx == fxGuid && e.path == path; });
  fx::SetRegistrations(tr, fxfiles::Format(entries));
  MarkProjectDirty();
}

// Registrations wait for the file's hash (hashed on the media library's thread).
void App::ProcessPendingFxFiles() {
  for (size_t i = 0; i < pendingFxFiles_.size();) {
    const PendingFxFile p = pendingFxFiles_[i];
    bool pending = false;
    const auto ref = media_.RefForPath(p.path, pending);
    if (pending) {
      ++i;
      continue;
    }
    pendingFxFiles_.erase(pendingFxFiles_.begin() + std::ptrdiff_t(i));
    MediaTrack* tr = fx::TrackByGuid(p.trackGuid);
    if (!tr) continue;
    if (!ref) {
      Tell("Cannot read " + p.path + ".");
      continue;
    }
    auto entries = fxfiles::Parse(fx::Registrations(tr));
    std::erase_if(entries, [&](const fxfiles::Entry& e) { return e.fx == p.fxGuid && e.path == p.path; });
    entries.push_back({p.fxGuid, ref->hash, media::BaseName(p.path), p.path});
    fx::SetRegistrations(tr, fxfiles::Format(entries));
    MarkProjectDirty();
  }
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
  const auto undo = engine_.NextUndoLabel();
  const auto redo = engine_.NextRedoLabel();
  const auto revert = engine_.RevertInProgress();
  j["history"] = {{"loaded", engine_.History().Size()},
                  {"more", engine_.History().More()},
                  {"can_undo", undo.has_value()},
                  {"undo_label", undo.value_or("")},
                  {"can_redo", redo.has_value()},
                  {"redo_label", redo.value_or("")},
                  {"running", !revert                                       ? ""
                              : *revert == SyncEngine::RevertKind::Undo ? "undo"
                              : *revert == SyncEngine::RevertKind::Redo ? "redo"
                                                                        : "restore"}};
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
  json plugins;
  plugins["manifest"] = plugins_.HasManifest() ? json(plugins_.LocalManifest().plugins.size()) : json(nullptr);
  json missing = json::array();
  for (const auto& m : plugins_.Missing()) {
    json owners = json::array();
    for (const auto& o : m.owners)
      owners.push_back({{"user_id", o.userId}, {"online", o.online}, {"incompatible", o.incompatible}});
    missing.push_back({{"plugin", m.fx.Display()}, {"tracks", m.tracks}, {"owners", owners}});
  }
  plugins["missing"] = missing;
  json transfers = json::array();
  for (const auto& t : plugins_.Transfers())
    transfers.push_back({{"id", t.id},
                         {"mine", t.mine},
                         {"peer", t.peer},
                         {"plugin", t.plugin.name},
                         {"format", t.plugin.format},
                         {"state", ToString(t.state)},
                         {"message", t.message}});
  plugins["transfers"] = transfers;
  j["plugins"] = plugins;
  json renders = json::array();
  for (const auto& t : renders_.LastPlan().tracks) {
    json missing = json::array();
    for (const auto& f : t.missingHere) missing.push_back(f.Display());
    json needers = json::array();
    for (const auto& n : t.needers) needers.push_back(n);
    renders.push_back({{"track", t.guid},
                       {"status", render::ToString(t.status)},
                       {"renderer", t.renderer},
                       {"needers", needers},
                       {"missing_here", missing},
                       {"rendering", renders_.Rendering() == t.guid}});
  }
  j["renders"] = renders;
  return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

}  // namespace reacollab::plugin
