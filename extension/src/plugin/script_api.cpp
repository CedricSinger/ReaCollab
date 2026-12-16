#include "plugin/script_api.h"

#include <algorithm>
#include <cstring>
#include <string>

#include "plugin/app.h"
#include "reaper_api.h"

namespace reacollab::plugin {

namespace {

const char* OrEmpty(const char* s) { return s ? s : ""; }

// ---- functions ----

// Returns "" on success (connection attempt started) or an error message.
const char* Connect(const char* server, const char* session, const char* userName,
                    const char* password, bool create) {
  static std::string lastError;
  App* app = App::Instance();
  if (!app) return "not loaded";
  Settings s = app->GetSettings();
  s.server = OrEmpty(server);
  s.session = OrEmpty(session);
  s.userName = OrEmpty(userName);
  s.password = OrEmpty(password);
  s.create = create;
  lastError = app->Connect(s);
  return lastError.c_str();
}

void Disconnect() {
  if (App* app = App::Instance()) app->Disconnect();
}

// Writes the session status as JSON; returns true while connected.
bool GetStatus(char* buf, int bufSize) {
  App* app = App::Instance();
  if (!app || !buf || bufSize <= 0) return false;
  const std::string json = app->StatusJson();
  if (static_cast<int>(json.size()) + 1 > bufSize) realloc_cmd_ptr(&buf, &bufSize, static_cast<int>(json.size()) + 1);
  const size_t n = std::min(json.size(), static_cast<size_t>(bufSize - 1));
  std::memcpy(buf, json.data(), n);
  buf[n] = '\0';
  return app->Client().State() == ConnState::Connected;
}

// ---- ReaScript glue ----

void* VConnect(void** a, int n) {
  if (n < 5) return nullptr;
  return const_cast<char*>(Connect(static_cast<const char*>(a[0]), static_cast<const char*>(a[1]),
                                   static_cast<const char*>(a[2]), static_cast<const char*>(a[3]),
                                   static_cast<bool>(reinterpret_cast<INT_PTR>(a[4]))));
}

void* VDisconnect(void**, int) {
  Disconnect();
  return nullptr;
}

void* VGetStatus(void** a, int n) {
  if (n < 2) return nullptr;
  return reinterpret_cast<void*>(static_cast<INT_PTR>(
      GetStatus(static_cast<char*>(a[0]), static_cast<int>(reinterpret_cast<INT_PTR>(a[1])))));
}

struct ApiFunc {
  const char* name;
  void* func;
  void* vararg;
  const char* def;  // return \0 arg types \0 arg names \0 help
};

const ApiFunc kFuncs[] = {
    {"ReaCollab_Connect", reinterpret_cast<void*>(&Connect), reinterpret_cast<void*>(&VConnect),
     "const char*\0const char*,const char*,const char*,const char*,bool\0"
     "server,session,userName,password,create\0"
     "Connects to a ReaCollab server (e.g. \"homeserver:8740\"). create=true creates the session "
     "(host). Returns \"\" if the connection attempt started, otherwise an error message. Poll "
     "ReaCollab_GetStatus for the result."},
    {"ReaCollab_Disconnect", reinterpret_cast<void*>(&Disconnect), reinterpret_cast<void*>(&VDisconnect),
     "void\0\0\0Leaves the current ReaCollab session and releases all locks."},
    {"ReaCollab_GetStatus", reinterpret_cast<void*>(&GetStatus), reinterpret_cast<void*>(&VGetStatus),
     "bool\0char*,int\0jsonOutNeedBig,jsonOutNeedBig_sz\0"
     "Returns true while connected, plus the session status as JSON: state, status, session, "
     "user_id, users, locks (with holder_name), recent notices, sync, media and history (what "
     "ReaCollab: Undo/Redo would revert)."},
};

void Apply(RegisterFn reg, bool add) {
  const std::string prefix = add ? "" : "-";
  for (const auto& f : kFuncs) {
    reg((prefix + "API_" + f.name).c_str(), f.func);
    reg((prefix + "APIdef_" + f.name).c_str(), const_cast<char*>(f.def));
    reg((prefix + "APIvararg_" + f.name).c_str(), f.vararg);
  }
}

}  // namespace

void RegisterScriptApi(RegisterFn reg) { Apply(reg, true); }
void UnregisterScriptApi(RegisterFn reg) { Apply(reg, false); }

}  // namespace reacollab::plugin
