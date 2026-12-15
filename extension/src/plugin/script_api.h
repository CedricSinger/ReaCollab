#pragma once

// ReaScript API (Lua/EEL/Python), e.g. from Lua:
//   reaper.ReaCollab_Connect("homeserver:8740", "band", "Alice", "secret", false)
//   local ok, json = reaper.ReaCollab_GetStatus()
//   reaper.ReaCollab_Disconnect()

namespace reacollab::plugin {

using RegisterFn = int (*)(const char* name, void* infostruct);

void RegisterScriptApi(RegisterFn reg);
void UnregisterScriptApi(RegisterFn reg);

}  // namespace reacollab::plugin
