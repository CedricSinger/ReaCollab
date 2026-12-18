#include "ui/session_window.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <utility>

#include "core/history.h"

#include <reaper_imgui_functions.h>

#include "core/version.h"
#include "plugin/app.h"
#include "reaper_api.h"

namespace reacollab::ui {

namespace {

constexpr int kGreen = 0x5FD068FF;
constexpr int kRed = 0xF06060FF;
constexpr int kYellow = 0xE8C547FF;
constexpr int kGray = 0x9A9A9AFF;

// "#rrggbb" -> 0xRRGGBBAA
int ParseColor(const std::string& hex) {
  if (hex.size() != 7 || hex[0] != '#') return kGray;
  char* end = nullptr;
  const unsigned long rgb = std::strtoul(hex.c_str() + 1, &end, 16);
  if (end != hex.c_str() + 7) return kGray;
  return static_cast<int>((rgb << 8) | 0xFF);
}

template <size_t N>
void Copy(std::array<char, N>& dst, const std::string& src) {
  std::snprintf(dst.data(), N, "%s", src.c_str());
}

int StateColor(ConnState s) {
  switch (s) {
    case ConnState::Connected: return kGreen;
    case ConnState::Failed: return kRed;
    case ConnState::Connecting:
    case ConnState::Reconnecting: return kYellow;
    default: return kGray;
  }
}

}  // namespace

SessionWindow::SessionWindow(plugin::App& app) : app_(app) {
  const auto& s = app_.GetSettings();
  Copy(server_, s.server);
  Copy(session_, s.session);
  Copy(userName_, s.userName);
  Copy(mediaFolder_, s.mediaFolder);
  create_ = s.create;
  LoadPluginSettings();
}

bool SessionWindow::EnsureImGui() {
  if (imguiLoaded_) return true;
  try {
    ImGui::init(app_.GetFunc);
    imguiLoaded_ = true;
  } catch (const ImGui_Error& e) {
    const std::string msg =
        std::string("ReaCollab needs ReaImGui ") + ImGui::version +
        " or newer for its window.\n\nInstall it with ReaPack: Extensions > ReaPack > Browse "
        "packages > \"ReaImGui\", then restart REAPER.\n\n(" + e.what() + ")";
    ShowMessageBox(msg.c_str(), "ReaCollab", 0);
  }
  return imguiLoaded_;
}

void SessionWindow::Toggle() {
  if (open_) {
    open_ = false;
    return;
  }
  if (EnsureImGui()) open_ = true;
}

void SessionWindow::ToggleHistory() {
  if (historyOpen_) {
    historyOpen_ = false;
    return;
  }
  if (EnsureImGui()) historyOpen_ = true;
}

void SessionWindow::TogglePlugins() {
  if (pluginsOpen_) {
    pluginsOpen_ = false;
    return;
  }
  if (EnsureImGui()) pluginsOpen_ = true;
}

void SessionWindow::Frame() {
  if (!open_ && !historyOpen_ && !pluginsOpen_) return;
  try {
    // The context is garbage-collected by ReaImGui when not used for a frame.
    if (!ctx_ || !ImGui::ValidatePtr(ctx_, "ImGui_Context*")) ctx_ = ImGui::CreateContext("ReaCollab");
    if (open_) {
      ImGui::SetNextWindowSize(ctx_, 440, 560, ImGui::Cond_FirstUseEver);
      bool keepOpen = true;
      if (ImGui::Begin(ctx_, "ReaCollab", &keepOpen)) {
        Draw();
        ImGui::End(ctx_);
      }
      if (!keepOpen) open_ = false;
    }
    if (historyOpen_) {
      ImGui::SetNextWindowSize(ctx_, 640, 480, ImGui::Cond_FirstUseEver);
      bool keepOpen = true;
      if (ImGui::Begin(ctx_, "ReaCollab History", &keepOpen)) {
        DrawHistory();
        ImGui::End(ctx_);
      }
      if (!keepOpen) historyOpen_ = false;
    }
    if (pluginsOpen_) {
      ImGui::SetNextWindowSize(ctx_, 560, 620, ImGui::Cond_FirstUseEver);
      bool keepOpen = true;
      if (ImGui::Begin(ctx_, "ReaCollab Plugins", &keepOpen)) {
        DrawPlugins();
        ImGui::End(ctx_);
      }
      if (!keepOpen) pluginsOpen_ = false;
    }
  } catch (const ImGui_Error& e) {
    open_ = historyOpen_ = pluginsOpen_ = false;
    ctx_ = nullptr;
    ShowConsoleMsg((std::string("ReaCollab: UI error: ") + e.what() + "\n").c_str());
  }
  ConfirmRestore();  // a modal dialog, outside of the ImGui frame
  auto later = std::move(later_);
  later_.clear();
  for (auto& f : later) f();
}

void SessionWindow::Draw() {
  auto& client = app_.Client();
  const ConnState st = client.State();
  ImGui::TextColored(ctx_, StateColor(st), client.Status().empty() ? "Not connected" : client.Status().c_str());

  if (st == ConnState::Disconnected || st == ConnState::Failed) {
    DrawConnectForm();
  } else {
    DrawSession();
  }
}

void SessionWindow::DrawConnectForm() {
  ImGui::Spacing(ctx_);
  ImGui::InputTextWithHint(ctx_, "Server", "homeserver:8740", server_.data(), static_cast<int>(server_.size()));
  ImGui::InputText(ctx_, "Session", session_.data(), static_cast<int>(session_.size()));
  ImGui::InputText(ctx_, "Your name", userName_.data(), static_cast<int>(userName_.size()));
  ImGui::InputText(ctx_, "Password", password_.data(), static_cast<int>(password_.size()),
                   ImGui::InputTextFlags_Password);
  ImGui::InputText(ctx_, "Media folder", mediaFolder_.data(), static_cast<int>(mediaFolder_.size()));
  ImGui::Checkbox(ctx_, "Create session (I am the host)", &create_);
  if (create_)
    ImGui::InputTextWithHint(ctx_, "Server create password", "only if the server requires one",
                             createPassword_.data(), static_cast<int>(createPassword_.size()),
                             ImGui::InputTextFlags_Password);
  DrawDeferMode();
  ImGui::TextWrapped(ctx_, create_ ? "If the session is new, the open project becomes its content. If it "
                                     "exists already, joining replaces the open project with it."
                                   : "Joining replaces the tracks, tempo map and markers of the open project "
                                     "with the session's. Open a new project tab first.");
  ImGui::Spacing(ctx_);
  if (ImGui::Button(ctx_, "Connect")) {
    plugin::Settings s = app_.GetSettings();
    s.server = server_.data();
    s.session = session_.data();
    s.userName = userName_.data();
    s.password = password_.data();
    s.create = create_;
    s.createPassword = createPassword_.data();
    s.mediaFolder = mediaFolder_.data();
    formError_ = app_.Connect(s);
  }
  if (!formError_.empty()) ImGui::TextColored(ctx_, kRed, formError_.c_str());
  ImGui::Spacing(ctx_);
  ImGui::TextDisabled(ctx_, ("ReaCollab " + std::string(Version())).c_str());
}

void SessionWindow::DrawSession() {
  auto& client = app_.Client();
  if (ImGui::Button(ctx_, "Disconnect")) {
    app_.Disconnect();
    return;
  }
  ImGui::SameLine(ctx_);
  if (ImGui::Button(ctx_, "History")) ToggleHistory();
  ImGui::SameLine(ctx_);
  if (ImGui::Button(ctx_, "Plugins")) TogglePlugins();
  const std::string sync = app_.Sync().StatusText();
  if (!sync.empty()) {
    ImGui::SameLine(ctx_);
    if (app_.Sync().Deferring() && app_.Sync().PendingChanges() > 0)
      ImGui::TextColored(ctx_, kYellow, sync.c_str());  // "N changes wait for playback to stop"
    else
      ImGui::TextDisabled(ctx_, sync.c_str());
  }

  DrawMediaProgress();

  ImGui::SeparatorText(ctx_, "People");
  for (const auto& u : client.Users()) {
    ImGui::PushID(ctx_, u.id.c_str());
    ImGui::ColorButton(ctx_, "##color", ParseColor(u.color), ImGui::ColorEditFlags_NoTooltip, 12, 12);
    ImGui::SameLine(ctx_);
    std::string label = u.name;
    if (u.id == client.UserId()) label += " (you)";
    if (!u.online) {
      ImGui::TextDisabled(ctx_, (label + "  offline").c_str());
    } else {
      if (u.presence && !u.presence->playState.empty() && u.presence->playState != "stopped")
        label += "  [" + u.presence->playState + "]";
      ImGui::Text(ctx_, label.c_str());
    }
    ImGui::PopID(ctx_);
  }

  ImGui::SeparatorText(ctx_, "Tracks");
  ImGui::TextDisabled(ctx_, "Select a track to edit it. Others see it as locked.");
  if (ImGui::BeginTable(ctx_, "tracks", 3, ImGui::TableFlags_RowBg | ImGui::TableFlags_Borders)) {
    ImGui::TableSetupColumn(ctx_, "#", ImGui::TableColumnFlags_WidthFixed, 28);
    ImGui::TableSetupColumn(ctx_, "Track", ImGui::TableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn(ctx_, "Being edited by", ImGui::TableColumnFlags_WidthFixed, 140);
    ImGui::TableHeadersRow(ctx_);
    for (const auto& row : app_.TrackRows()) {
      ImGui::TableNextRow(ctx_);
      ImGui::TableNextColumn(ctx_);
      ImGui::Text(ctx_, std::to_string(row.track.index).c_str());
      ImGui::TableNextColumn(ctx_);
      ImGui::Text(ctx_, row.track.name.c_str());
      ImGui::TableNextColumn(ctx_);
      if (row.mine) {
        ImGui::TextColored(ctx_, kGreen, "you");
      } else if (row.pending) {
        ImGui::TextDisabled(ctx_, "requesting...");
      } else if (!row.holderId.empty()) {
        const auto* u = client.FindUser(row.holderId);
        ImGui::TextColored(ctx_, u ? ParseColor(u->color) : kGray, client.UserName(row.holderId).c_str());
      } else {
        ImGui::TextDisabled(ctx_, "-");
      }
    }
    ImGui::EndTable(ctx_);
  }

  ImGui::SeparatorText(ctx_, "Playback");
  DrawDeferMode();

  const auto& notices = client.Notices();
  if (!notices.empty()) {
    ImGui::SeparatorText(ctx_, "Notices");
    const size_t first = notices.size() > 5 ? notices.size() - 5 : 0;
    for (size_t i = notices.size(); i-- > first;) {
      const auto& n = notices[i];
      // Lock notices name the holder and need the track; sync notices are complete sentences.
      const std::string text = n.object.type == "track" && !n.holderName.empty()
                                   ? "Track " + app_.TrackName(n.object.id) + ": " + n.text
                                   : n.text;
      ImGui::TextWrapped(ctx_, text.c_str());
    }
  }
}

namespace {

// Local time of an RFC 3339 timestamp: "14:03:12", or "12-15 14:03" on another day.
std::string LocalTime(const std::string& ts) {
  const auto t = history::ParseTime(ts);
  if (!t) return {};
  const std::time_t secs = static_cast<std::time_t>(*t);
  const std::time_t now = std::time(nullptr);
  std::tm tm{}, today{};
#ifdef _WIN32
  localtime_s(&tm, &secs);
  localtime_s(&today, &now);
#else
  localtime_r(&secs, &tm);
  localtime_r(&now, &today);
#endif
  char buf[32];
  if (tm.tm_year == today.tm_year && tm.tm_yday == today.tm_yday)
    std::strftime(buf, sizeof buf, "%H:%M:%S", &tm);
  else
    std::strftime(buf, sizeof buf, "%m-%d %H:%M", &tm);
  return buf;
}

constexpr int kMaxHistoryRows = 500;  // newest first; older ones stay loaded but are not drawn

}  // namespace

// The shared history (ARCHITECTURE.md §9): who changed what, collab undo/redo, restore.
void SessionWindow::DrawHistory() {
  auto& client = app_.Client();
  if (!app_.InSession()) {
    ImGui::TextWrapped(ctx_, "Connect to a session to see its history.");
    return;
  }
  const SyncEngine& sync = app_.Sync();
  const auto undo = sync.NextUndoLabel();
  const auto redo = sync.NextRedoLabel();
  const bool running = sync.RevertInProgress().has_value();

  ImGui::BeginDisabled(ctx_, !undo || running);
  if (ImGui::Button(ctx_, ("Undo " + (undo && !undo->empty() ? "\"" + *undo + "\"" : std::string("my last change")) +
                           "##undo").c_str()))
    app_.Undo();
  ImGui::EndDisabled(ctx_);
  ImGui::SameLine(ctx_);
  ImGui::BeginDisabled(ctx_, !redo || running);
  if (ImGui::Button(ctx_, ("Redo" + (redo && !redo->empty() ? " \"" + *redo + "\"" : std::string()) + "##redo").c_str()))
    app_.Redo();
  ImGui::EndDisabled(ctx_);
  if (running) {
    ImGui::SameLine(ctx_);
    ImGui::TextDisabled(ctx_, sync.StatusText().c_str());
  }
  ImGui::TextDisabled(ctx_, "Undo only reverts your own changes. Bind Ctrl+Z / Ctrl+Shift+Z to the actions "
                            "\"ReaCollab: Undo\" and \"ReaCollab: Redo\".");

  const auto& h = sync.History();
  const auto& rows = h.Rows();
  const auto& steps = h.Steps();
  const int flags = ImGui::TableFlags_RowBg | ImGui::TableFlags_Borders | ImGui::TableFlags_ScrollY |
                    ImGui::TableFlags_SizingStretchProp;
  if (ImGui::BeginTable(ctx_, "history", 5, flags, 0, -30)) {
    ImGui::TableSetupScrollFreeze(ctx_, 0, 1);
    ImGui::TableSetupColumn(ctx_, "Time", ImGui::TableColumnFlags_WidthFixed, 80);
    ImGui::TableSetupColumn(ctx_, "Who", ImGui::TableColumnFlags_WidthFixed, 90);
    ImGui::TableSetupColumn(ctx_, "Change", ImGui::TableColumnFlags_WidthStretch, 2);
    ImGui::TableSetupColumn(ctx_, "Objects", ImGui::TableColumnFlags_WidthStretch, 2);
    ImGui::TableSetupColumn(ctx_, "", ImGui::TableColumnFlags_WidthFixed, 60);
    ImGui::TableHeadersRow(ctx_);
    int drawn = 0;
    for (size_t i = rows.size(); i-- > 0 && drawn < kMaxHistoryRows; ++drawn) {
      const history::Row& r = rows[i];
      ImGui::PushID(ctx_, std::to_string(r.firstSeq).c_str());
      ImGui::TableNextRow(ctx_);
      ImGui::TableNextColumn(ctx_);
      ImGui::TextDisabled(ctx_, LocalTime(r.ts).c_str());
      ImGui::TableNextColumn(ctx_);
      const auto* u = client.FindUser(r.author);
      const std::string who = r.author == client.UserId() ? "you" : client.UserName(r.author);
      ImGui::TextColored(ctx_, u ? ParseColor(u->color) : kGray, who.c_str());
      ImGui::TableNextColumn(ctx_);
      const std::string label = r.label.empty() ? "edit" : r.label;
      const bool undone = r.step >= 0 && (r.kind == history::TxKind::Normal || r.kind == history::TxKind::Restore) &&
                          steps[size_t(r.step)].undone;
      switch (r.kind) {
        case history::TxKind::Undo: ImGui::TextDisabled(ctx_, ("Undo: " + label).c_str()); break;
        case history::TxKind::Redo: ImGui::TextDisabled(ctx_, ("Redo: " + label).c_str()); break;
        default:
          if (undone) ImGui::TextDisabled(ctx_, (label + "  (undone)").c_str());
          else ImGui::Text(ctx_, label.c_str());
      }
      ImGui::TableNextColumn(ctx_);
      std::string objects;
      for (size_t k = 0; k < r.objects.size() && k < 3; ++k)
        objects += (k ? ", " : "") + app_.ObjectName(r.objects[k]);
      if (r.objects.size() > 3) objects += " +" + std::to_string(r.objects.size() - 3);
      ImGui::TextWrapped(ctx_, objects.c_str());
      ImGui::TableNextColumn(ctx_);
      ImGui::BeginDisabled(ctx_, running || i + 1 == rows.size());  // the newest one is the current state
      if (ImGui::SmallButton(ctx_, "Restore")) {
        restoreSeq_ = r.lastSeq;
        restoreLabel_ = (r.kind == history::TxKind::Undo ? "Undo: " : r.kind == history::TxKind::Redo ? "Redo: " : "") +
                        label;
      }
      ImGui::EndDisabled(ctx_);
      ImGui::PopID(ctx_);
    }
    ImGui::EndTable(ctx_);
  }
  if (h.More()) {
    ImGui::BeginDisabled(ctx_, sync.HistoryLoading());
    if (ImGui::Button(ctx_, "Load older entries")) app_.LoadOlderHistory();
    ImGui::EndDisabled(ctx_);
  } else {
    ImGui::TextDisabled(ctx_, (std::to_string(rows.size()) + " entries").c_str());
  }
}

void SessionWindow::ConfirmRestore() {
  if (restoreSeq_ < 0) return;
  const int64_t seq = restoreSeq_;
  const std::string label = restoreLabel_;
  restoreSeq_ = -1;
  const std::string msg = "Put the whole project back to how it was right after \"" + label +
                          "\"?\n\nEvery object changed since then is reverted, also other people's changes. "
                          "This needs all of them to be free (nobody else editing them). The restore itself "
                          "can be undone.";
  if (ShowMessageBox(msg.c_str(), "ReaCollab: Restore", 1 /* OK, Cancel */) == 1) app_.RestoreTo(seq, label);
}

// "Uploading guitar.wav: 45 % (2 more)"
void SessionWindow::DrawMediaProgress() {
  const auto p = app_.Media().Progress();
  if (!p.current.empty()) {
    const size_t queued = p.uploads + p.downloads;  // includes the running one
    const size_t more = queued > 0 ? queued - 1 : 0;
    std::string text = std::string(p.currentUpload ? "Uploading " : "Downloading ") + p.current;
    if (p.currentTotal > 0) text += ": " + std::to_string(p.currentDone * 100 / p.currentTotal) + " %";
    if (more > 0) text += " (" + std::to_string(more) + " more)";
    ImGui::TextDisabled(ctx_, text.c_str());
  } else if (p.hashing > 0) {
    ImGui::TextDisabled(ctx_, ("Preparing " + std::to_string(p.hashing) + " media file(s)...").c_str());
  }
}

// Whether other people's changes wait while you listen (ARCHITECTURE.md §8).
void SessionWindow::DrawDeferMode() {
  using Mode = SyncEngine::DeferMode;
  static constexpr std::pair<Mode, const char*> kModes[] = {
      {Mode::Always, "while playing or recording"},
      {Mode::RecordingOnly, "only while recording"},
      {Mode::Never, "never"},
  };
  const Mode current = app_.GetSettings().deferMode;
  const char* preview = kModes[0].second;
  for (const auto& [m, label] : kModes)
    if (m == current) preview = label;
  ImGui::SetNextItemWidth(ctx_, 200);
  if (ImGui::BeginCombo(ctx_, "Hold others' changes", preview)) {
    for (const auto& [m, label] : kModes) {
      bool selected = m == current;
      if (ImGui::Selectable(ctx_, label, &selected)) app_.SetDeferMode(m);
    }
    ImGui::EndCombo(ctx_);
  }
}

}  // namespace reacollab::ui
