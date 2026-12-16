#include "ui/session_window.h"

#include <cstdio>
#include <cstdlib>
#include <utility>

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

void SessionWindow::Frame() {
  if (!open_) return;
  try {
    // The context is garbage-collected by ReaImGui when not used for a frame.
    if (!ctx_ || !ImGui::ValidatePtr(ctx_, "ImGui_Context*")) ctx_ = ImGui::CreateContext("ReaCollab");
    ImGui::SetNextWindowSize(ctx_, 440, 560, ImGui::Cond_FirstUseEver);
    bool keepOpen = true;
    if (ImGui::Begin(ctx_, "ReaCollab", &keepOpen)) {
      Draw();
      ImGui::End(ctx_);
    }
    if (!keepOpen) open_ = false;
  } catch (const ImGui_Error& e) {
    open_ = false;
    ctx_ = nullptr;
    ShowConsoleMsg((std::string("ReaCollab: UI error: ") + e.what() + "\n").c_str());
  }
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
