// ReaCollab REAPER extension entry point.

#include <string>

#include "core/version.h"
#include "reaper_api.h"

namespace {

constexpr const char* kShowWindowId = "REACOLLAB_SHOW_WINDOW";
constexpr const char* kShowWindowName = "ReaCollab: Show window";

custom_action_register_t g_showWindowAction{0, kShowWindowId, kShowWindowName, nullptr};
int g_showWindowCmd = 0;

void ShowMainWindow() {
  // Placeholder until the ReaImGui session window exists (M2).
  const std::string msg = "ReaCollab " + std::string(reacollab::Version()) +
                          " is loaded.\n\nThe session window arrives in a later milestone.";
  ShowMessageBox(msg.c_str(), "ReaCollab", 0);
}

bool OnAction(KbdSectionInfo* sec, int command, int /*val*/, int /*val2*/, int /*relmode*/,
              HWND /*hwnd*/) {
  if (sec && sec->uniqueID != 0) return false;  // main section only
  if (g_showWindowCmd != 0 && command == g_showWindowCmd) {
    ShowMainWindow();
    return true;
  }
  return false;
}

bool Register() {
  g_showWindowCmd = plugin_register("custom_action", &g_showWindowAction);
  if (g_showWindowCmd == 0) return false;
  plugin_register("hookcommand2", reinterpret_cast<void*>(&OnAction));
  return true;
}

void Unregister() {
  plugin_register("-hookcommand2", reinterpret_cast<void*>(&OnAction));
  if (g_showWindowCmd != 0) {
    plugin_register("-custom_action", &g_showWindowAction);
    g_showWindowCmd = 0;
  }
}

}  // namespace

extern "C" REAPER_PLUGIN_DLL_EXPORT int REAPER_PLUGIN_ENTRYPOINT(
    REAPER_PLUGIN_HINSTANCE /*hInstance*/, reaper_plugin_info_t* rec) {
  if (!rec) {  // unload
    Unregister();
    return 0;
  }

  if (rec->caller_version != REAPER_PLUGIN_VERSION || !rec->GetFunc) return 0;

  // Returns the number of functions that could not be loaded.
  if (REAPERAPI_LoadAPI(rec->GetFunc) != 0) return 0;

  if (!Register()) {
    Unregister();
    return 0;
  }
  return 1;
}
