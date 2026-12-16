#pragma once

#include <array>
#include <cstdint>
#include <string>

class ImGui_Context;

namespace reacollab::plugin {
class App;
}

namespace reacollab::ui {

// The ReaCollab windows (ReaImGui): the session window (connect form, users, tracks with
// lock owners) and the history window. Both share one ImGui context.
class SessionWindow {
 public:
  explicit SessionWindow(plugin::App& app);

  void Toggle();
  void ToggleHistory();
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

  plugin::App& app_;
  bool open_ = false;
  bool historyOpen_ = false;
  int64_t restoreSeq_ = -1;  // asked in the history window; confirmed after the frame
  std::string restoreLabel_;
  bool imguiLoaded_ = false;
  ImGui_Context* ctx_ = nullptr;

  std::array<char, 256> server_{};
  std::array<char, 128> session_{};
  std::array<char, 128> userName_{};
  std::array<char, 128> password_{};
  std::array<char, 1024> mediaFolder_{};
  bool create_ = false;
  std::string formError_;
};

}  // namespace reacollab::ui
