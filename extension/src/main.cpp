// ReaCollab REAPER extension entry point.

#include "plugin/app.h"
#include "reaper_api.h"

extern "C" REAPER_PLUGIN_DLL_EXPORT int REAPER_PLUGIN_ENTRYPOINT(
    REAPER_PLUGIN_HINSTANCE /*hInstance*/, reaper_plugin_info_t* rec) {
  if (!rec) {  // unload
    reacollab::plugin::App::Destroy();
    return 0;
  }

  if (rec->caller_version != REAPER_PLUGIN_VERSION || !rec->GetFunc) return 0;

  // Returns the number of functions that could not be loaded.
  if (REAPERAPI_LoadAPI(rec->GetFunc) != 0) return 0;

  return reacollab::plugin::App::Create(rec) ? 1 : 0;
}
