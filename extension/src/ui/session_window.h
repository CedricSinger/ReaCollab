#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

class ImGui_Context;

namespace reacollab::plugin {
class App;
}

namespace reacollab::ui {

// The ReaCollab windows (ReaImGui): the session window (connect form, users, tracks with
// lock owners), the history window and the plugins window. They share one ImGui context.
class SessionWindow {
 public:
  explicit SessionWindow(plugin::App& app);

  void Toggle();
  void ToggleHistory();
  void TogglePlugins();
  void Frame();  // call once per timer tick
  bool Visible() const { return open_; }

 private:
  bool EnsureImGui();
  void Draw();
  void DrawConnectForm();
  void DrawSession();
  void DrawDeferMode();
  void DrawMediaProgress();
  void DrawHistory();
  void ConfirmRestore();
  // Plugins window (plugins_window.cpp).
  void DrawPlugins();
  void DrawMissingPlugins();
  void DrawTransfers();
  void DrawRenders();
  void DrawPluginFiles();
  void DrawPluginSettings();
  void LoadPluginSettings();
  // Modal dialogs (file choosers, the disclaimer) run after the frame.
  void Later(std::function<void()> f) { later_.push_back(std::move(f)); }

  plugin::App& app_;
  bool open_ = false;
  bool historyOpen_ = false;
  bool pluginsOpen_ = false;
  std::vector<std::function<void()>> later_;
  std::map<std::string, std::vector<std::string>> fxCandidates_;  // FX GUID -> paths found
  std::map<std::string, std::vector<std::string>> extras_;        // request id -> extra files to send
  std::array<char, 1024> pluginDataFolder_{};
  std::map<std::string, std::array<char, 1024>> installFolders_;
  int maxPackageMB_ = 2048;
  int64_t restoreSeq_ = -1;  // asked in the history window; confirmed after the frame
  std::string restoreLabel_;
  bool imguiLoaded_ = false;
  ImGui_Context* ctx_ = nullptr;

  std::array<char, 256> server_{};
  std::array<char, 128> session_{};
  std::array<char, 128> userName_{};
  std::array<char, 128> password_{};
  std::array<char, 128> createPassword_{};
  std::array<char, 1024> mediaFolder_{};
  bool create_ = false;
  std::string formError_;
};

}  // namespace reacollab::ui
