// The plugins window (ARCHITECTURE.md §12): plug-ins the project uses that are missing here,
// asking others for them, answering their requests, installing what was sent, files that
// plug-ins load (samples, impulse responses), and where all of that goes.

#include <algorithm>
#include <cstdio>

#include <reaper_imgui_functions.h>

#include "core/plugins.h"
#include "plugin/app.h"
#include "reaper_api.h"
#include "ui/session_window.h"

namespace reacollab::ui {

namespace {

constexpr int kRed = 0xF06060FF;
constexpr int kYellow = 0xE8C547FF;

template <size_t N>
void Copy(std::array<char, N>& dst, const std::string& src) {
  std::snprintf(dst.data(), N, "%s", src.c_str());
}

std::string ChooseFile(const char* title) {
  std::string buf(4096, '\0');
  if (!GetUserFileNameForRead(buf.data(), title, "")) return {};
  buf.resize(std::char_traits<char>::length(buf.data()));
  return buf;
}

std::string FileName(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string StateText(const Transfer& t) {
  switch (t.state) {
    case TransferState::Waiting: return "waiting for an answer";
    case TransferState::Offered: return "ready to install";
    case TransferState::Downloading: return "downloading";
    case TransferState::Installing: return "installing";
    case TransferState::Installed: return "installed";
    case TransferState::Asked: return "asks you for it";
    case TransferState::Packing: return "packing";
    case TransferState::Uploading: return "uploading";
    case TransferState::Sent: return "sent, waiting for them to install it";
    case TransferState::Received: return "installed by them";
    case TransferState::Declined: return "declined";
    case TransferState::Failed: return "failed";
  }
  return "";
}

bool Finished(TransferState s) {
  return s == TransferState::Installed || s == TransferState::Received || s == TransferState::Declined ||
         s == TransferState::Failed;
}

}  // namespace

void SessionWindow::LoadPluginSettings() {
  const auto& s = app_.GetSettings();
  Copy(pluginDataFolder_, s.pluginDataFolder);
  for (const auto& f : plugin::InstallFormats()) {
    auto it = s.installFolders.find(f);
    Copy(installFolders_[f], it == s.installFolders.end() ? std::string() : it->second);
  }
  maxPackageMB_ = s.maxPackageMB;
}

void SessionWindow::DrawPlugins() {
  auto& sync = app_.Plugins();
  if (app_.PluginHost().Busy()) {
    ImGui::TextDisabled(ctx_, "Reading the installed plug-ins...");
  } else if (sync.HasManifest()) {
    ImGui::TextDisabled(ctx_, (std::to_string(sync.LocalManifest().plugins.size()) + " plug-ins installed here").c_str());
  } else {
    ImGui::TextDisabled(ctx_, "Installed plug-ins are read when you connect.");
  }
  ImGui::SameLine(ctx_);
  ImGui::BeginDisabled(ctx_, app_.PluginHost().Busy());
  if (ImGui::SmallButton(ctx_, "Read again")) app_.PluginHost().RefreshManifest();
  ImGui::EndDisabled(ctx_);

  if (!app_.InSession()) {
    ImGui::TextWrapped(ctx_, "Connect to a session to see which plug-ins are missing and to exchange them.");
  } else {
    DrawMissingPlugins();
    DrawRenders();
    DrawTransfers();
  }
  DrawPluginFiles();
  DrawPluginSettings();
}

void SessionWindow::DrawMissingPlugins() {
  auto& sync = app_.Plugins();
  auto& client = app_.Client();
  ImGui::SeparatorText(ctx_, "Missing here");
  const auto missing = sync.Missing();
  if (missing.empty()) ImGui::TextDisabled(ctx_, "Every plug-in the project uses is installed.");
  for (const auto& m : missing) {
    ImGui::PushID(ctx_, (m.fx.Display() + m.fx.file).c_str());
    std::string tracks;
    for (size_t i = 0; i < m.tracks.size() && i < 3; ++i) tracks += (i ? ", " : "") + app_.TrackName(m.tracks[i]);
    if (m.tracks.size() > 3) tracks += " +" + std::to_string(m.tracks.size() - 3);
    ImGui::BulletText(ctx_, m.fx.Display().c_str());
    ImGui::SameLine(ctx_);
    ImGui::TextDisabled(ctx_, ("on " + tracks).c_str());
    ImGui::Indent(ctx_);
    if (m.owners.empty()) ImGui::TextDisabled(ctx_, "Nobody in the session has it installed.");
    for (const auto& o : m.owners) {
      ImGui::PushID(ctx_, o.userId.c_str());
      const bool usable = o.online && o.incompatible.empty();
      bool asked = false;  // a request to this person for this plugin is under way
      for (const auto& t : sync.Transfers())
        if (t.mine && t.peer == o.userId && t.plugin == o.entry && TransferActive(t.state)) asked = true;
      ImGui::BeginDisabled(ctx_, !usable || asked);
      if (ImGui::SmallButton(ctx_, ("Ask " + client.UserName(o.userId)).c_str())) {
        const plugins::FxUse fx = m.fx;
        const std::string owner = o.userId;
        Later([this, fx, owner] {
          if (app_.ConfirmPluginDisclaimer()) app_.Plugins().Request(fx, owner);
        });
      }
      ImGui::EndDisabled(ctx_);
      if (asked) {
        ImGui::SameLine(ctx_);
        ImGui::TextDisabled(ctx_, "(asked; see Requests below)");
      } else if (!o.incompatible.empty()) {
        ImGui::SameLine(ctx_);
        ImGui::TextDisabled(ctx_, ("(" + o.incompatible + ")").c_str());
      } else if (!o.online) {
        ImGui::SameLine(ctx_);
        ImGui::TextDisabled(ctx_, "(offline)");
      } else if (!o.entry.version.empty()) {
        ImGui::SameLine(ctx_);
        ImGui::TextDisabled(ctx_, ("version " + o.entry.version).c_str());
      }
      ImGui::PopID(ctx_);
    }
    ImGui::Unindent(ctx_);
    ImGui::PopID(ctx_);
  }

  const auto versions = sync.VersionWarnings();
  if (!versions.empty()) {
    ImGui::SeparatorText(ctx_, "Different versions");
    for (const auto& v : versions) {
      std::string text = v.fx.Display() + ": you have " + (v.mine.empty() ? "?" : v.mine);
      for (const auto& [user, version] : v.others) text += ", " + client.UserName(user) + " " + version;
      ImGui::BulletText(ctx_, text.c_str());
    }
    ImGui::TextDisabled(ctx_, "Different versions may sound different or not load each other's settings.");
  }
}

// Remote rendering (§12.5): tracks this machine plays as audio rendered by someone else, and
// tracks it renders for others.
void SessionWindow::DrawRenders() {
  auto& client = app_.Client();
  const auto& plan = app_.Renders().LastPlan();
  if (plan.tracks.empty()) return;
  ImGui::SeparatorText(ctx_, "Rendered audio");
  const std::string me = client.UserId();
  for (const auto& t : plan.tracks) {
    const std::string name = app_.TrackName(t.guid);
    const bool rendering = app_.Renders().Rendering() == t.guid;
    if (t.MissingHere()) {
      std::string text;
      int color = 0;
      switch (t.status) {
        case render::Status::Current:
          text = "plays as audio rendered by " + client.UserName(t.render ? t.render->renderer : t.renderer);
          break;
        case render::Status::Updating:
          text = "plays the last rendered audio; " + client.UserName(t.renderer) + " renders the changes";
          color = kYellow;
          break;
        case render::Status::Waiting:
          text = "waiting for " + client.UserName(t.renderer) + " to render it";
          color = kYellow;
          break;
        case render::Status::NoRenderer:
          text = t.render ? "plays old rendered audio: nobody online can render the changes"
                          : "silent here: nobody online has its plug-ins";
          color = kRed;
          break;
      }
      ImGui::BulletText(ctx_, name.c_str());
      ImGui::SameLine(ctx_);
      if (color) ImGui::TextColored(ctx_, color, text.c_str());
      else ImGui::TextDisabled(ctx_, text.c_str());
    } else if (t.renderer == me) {
      std::string needers;
      for (size_t i = 0; i < t.needers.size(); ++i) needers += (i ? ", " : "") + client.UserName(t.needers[i]);
      ImGui::BulletText(ctx_, name.c_str());
      ImGui::SameLine(ctx_);
      ImGui::TextDisabled(ctx_, ((rendering ? "rendering for " : "you render it for ") + needers).c_str());
    }
  }
  ImGui::TextDisabled(ctx_, "Edit these tracks as usual; mute and fader apply to the rendered audio here.");
}

void SessionWindow::DrawTransfers() {
  auto& sync = app_.Plugins();
  auto& client = app_.Client();
  const auto& transfers = sync.Transfers();
  if (transfers.empty()) return;
  ImGui::SeparatorText(ctx_, "Requests");
  for (const auto& t : transfers) {
    ImGui::PushID(ctx_, t.id.c_str());
    const std::string who = client.UserName(t.peer);
    const std::string head = t.mine ? t.plugin.name + " from " + who : who + ": " + t.plugin.name;
    const int color = t.state == TransferState::Failed     ? kRed
                      : Finished(t.state)                   ? 0
                      : t.state == TransferState::Asked || t.state == TransferState::Offered ? kYellow
                                                                                              : 0;
    if (color) ImGui::TextColored(ctx_, color, (head + " - " + StateText(t)).c_str());
    else ImGui::Text(ctx_, (head + " - " + StateText(t)).c_str());
    if (!t.message.empty()) ImGui::TextWrapped(ctx_, t.message.c_str());

    const std::string id = t.id;
    if (t.state == TransferState::Asked) {
      ImGui::Indent(ctx_);
      if (t.files.empty()) ImGui::TextColored(ctx_, kRed, "The plug-in's files were not found on this machine.");
      for (const auto& f : t.files) ImGui::BulletText(ctx_, f.c_str());
      auto& extras = extras_[id];
      for (size_t i = 0; i < extras.size(); ++i) {
        ImGui::PushID(ctx_, std::to_string(i).c_str());
        ImGui::BulletText(ctx_, ("extra: " + extras[i]).c_str());
        ImGui::SameLine(ctx_);
        if (ImGui::SmallButton(ctx_, "x")) {
          extras.erase(extras.begin() + std::ptrdiff_t(i));
          ImGui::PopID(ctx_);
          break;
        }
        ImGui::PopID(ctx_);
      }
      if (ImGui::SmallButton(ctx_, "Add a file...")) Later([this, id] {
          if (auto f = ChooseFile("File to send along with the plug-in"); !f.empty()) extras_[id].push_back(f);
        });
      ImGui::SetItemTooltip(ctx_, "Presets, licenses or data the plug-in needs. They go to the other side's "
                                  "plugin data folder.");
      ImGui::BeginDisabled(ctx_, t.files.empty());
      if (ImGui::Button(ctx_, "Send")) Later([this, id] {
          if (!app_.ConfirmPluginDisclaimer()) return;
          app_.Plugins().Send(id, extras_[id]);
          extras_.erase(id);
        });
      ImGui::EndDisabled(ctx_);
      ImGui::SameLine(ctx_);
      if (ImGui::Button(ctx_, "Decline")) {
        app_.Plugins().Decline(id, "not available");
        extras_.erase(id);
      }
      ImGui::Unindent(ctx_);
    } else if (t.state == TransferState::Offered) {
      ImGui::Indent(ctx_);
      std::string info = t.package.format + ", " + FormatSize(t.package.size);
      if (!t.package.version.empty()) info += ", version " + t.package.version;
      ImGui::TextDisabled(ctx_, info.c_str());
      if (ImGui::Button(ctx_, "Install")) Later([this, id] {
          if (app_.ConfirmPluginDisclaimer()) app_.Plugins().Accept(id);
        });
      ImGui::SameLine(ctx_);
      if (ImGui::Button(ctx_, "Discard")) app_.Plugins().Discard(id);
      ImGui::Unindent(ctx_);
    } else if (Finished(t.state)) {
      if (ImGui::SmallButton(ctx_, "Dismiss")) app_.Plugins().Dismiss(id);
    }
    ImGui::PopID(ctx_);
  }
}

// §12.4: files a plug-in loads from disk, registered per FX so they travel with the project.
void SessionWindow::DrawPluginFiles() {
  ImGui::SeparatorText(ctx_, "Plugin files");
  const auto view = app_.SelectedTrackFx();
  if (!view) {
    ImGui::TextDisabled(ctx_, "Select a track to see its FX.");
    return;
  }
  ImGui::TextDisabled(ctx_, ("Track " + view->trackName).c_str());
  if (view->rows.empty()) ImGui::TextDisabled(ctx_, "No FX on this track.");
  for (const auto& row : view->rows) {
    ImGui::PushID(ctx_, row.fx.guid.c_str());
    if (ImGui::TreeNode(ctx_, (row.fx.name + (row.files.empty() ? "" : "  (" + std::to_string(row.files.size()) + ")") +
                               "###fx").c_str())) {
      if (!row.readable)
        ImGui::TextWrapped(ctx_, ("ReaCollab cannot change file paths in " + row.fx.type +
                                  " plug-ins. Keep their files at the same place on every machine.")
                                     .c_str());
      const auto found = fxCandidates_.find(row.fx.guid);
      for (const auto& f : row.files) {
        ImGui::PushID(ctx_, f.path.c_str());
        ImGui::BulletText(ctx_, f.fileName.c_str());
        ImGui::SetItemTooltip(ctx_, f.path.c_str());
        // After "Find files": a registered path the plug-in no longer uses (another file loaded).
        if (row.readable && found != fxCandidates_.end() &&
            std::find(found->second.begin(), found->second.end(), f.path) == found->second.end()) {
          ImGui::SameLine(ctx_);
          ImGui::TextColored(ctx_, kYellow, "(not in the plug-in's state any more)");
        }
        ImGui::SameLine(ctx_);
        if (ImGui::SmallButton(ctx_, "Remove")) app_.RemoveFxFile(view->trackGuid, row.fx.guid, f.path);
        ImGui::PopID(ctx_);
      }
      if (row.readable) {
        if (ImGui::SmallButton(ctx_, "Find files")) fxCandidates_[row.fx.guid] = app_.FxFileCandidates(view->trackGuid, row.fx.guid);
        ImGui::SetItemTooltip(ctx_, "Looks for paths of existing files in the plug-in's current state.");
        ImGui::SameLine(ctx_);
      }
      const std::string track = view->trackGuid, fx = row.fx.guid;
      if (ImGui::SmallButton(ctx_, "Add a file...")) Later([this, track, fx] {
          if (auto f = ChooseFile("File the plug-in loads"); !f.empty()) app_.AddFxFile(track, fx, f);
        });
      if (auto it = fxCandidates_.find(row.fx.guid); it != fxCandidates_.end()) {
        int shown = 0;
        for (const auto& path : it->second) {
          if (std::any_of(row.files.begin(), row.files.end(), [&](const auto& f) { return f.path == path; })) continue;
          ++shown;
          ImGui::PushID(ctx_, path.c_str());
          if (ImGui::SmallButton(ctx_, "Share")) app_.AddFxFile(track, fx, path);
          ImGui::SameLine(ctx_);
          ImGui::TextWrapped(ctx_, path.c_str());
          ImGui::PopID(ctx_);
        }
        if (shown == 0) ImGui::TextDisabled(ctx_, "No (other) file paths found in its state.");
      }
      ImGui::TreePop(ctx_);
    }
    ImGui::PopID(ctx_);
  }
  ImGui::TextDisabled(ctx_, "Shared files are sent with the track. Others get them in their plugin data folder "
                            "and the plug-in is pointed there.");
}

void SessionWindow::DrawPluginSettings() {
  if (!ImGui::CollapsingHeader(ctx_, "Folders and limits")) return;
  ImGui::InputText(ctx_, "Plugin data folder", pluginDataFolder_.data(), int(pluginDataFolder_.size()));
  ImGui::SetItemTooltip(ctx_, "Files shared for plug-ins (samples, impulse responses) and extra files sent with "
                              "plug-ins are stored here.");
  for (const auto& f : plugin::InstallFormats()) {
    auto& buf = installFolders_[f];
    ImGui::InputText(ctx_, ("Install " + f + " to").c_str(), buf.data(), int(buf.size()));
  }
  ImGui::TextDisabled(ctx_, "JSFX are installed into REAPER's Effects folder. REAPER must scan the install folders.");
  ImGui::InputInt(ctx_, "Largest package (MB)", &maxPackageMB_, 100, 1000);
  maxPackageMB_ = std::clamp(maxPackageMB_, 1, 4000);
  if (ImGui::Button(ctx_, "Save")) {
    auto& s = app_.GetSettings();
    s.pluginDataFolder = pluginDataFolder_.data();
    for (auto& [f, buf] : installFolders_) s.installFolders[f] = buf.data();
    s.maxPackageMB = maxPackageMB_;
    s.Save();
    app_.ApplyPluginSettings();
  }
  ImGui::SameLine(ctx_);
  if (ImGui::Button(ctx_, "Defaults")) {
    for (const auto& f : plugin::InstallFormats()) Copy(installFolders_[f], plugin::DefaultInstallFolder(f));
  }
}

}  // namespace reacollab::ui
