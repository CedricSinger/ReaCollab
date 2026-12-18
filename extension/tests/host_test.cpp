// Loads the built extension like REAPER does and exercises its entry point
// against a fake host: API import, action registration, action dispatch and
// unregistration on unload.
//
// Usage: reacollab_host_test <path-to-reaper_reacollab.{dll,dylib,so}>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include <reaper_plugin.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

int g_failures = 0;
#define EXPECT(expr)                                                          \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, \
                   #expr);                                                    \
      ++g_failures;                                                           \
    }                                                                         \
  } while (0)

constexpr int kFakeCommandId = 54321;

std::map<std::string, void*> g_registered;  // name -> infostruct
std::map<std::string, std::pair<int, std::string>> g_actions;  // idStr -> (command id, name)
int g_messageBoxes = 0;
int g_nativeUndos = 0;
int g_nativeRedos = 0;
std::string g_lastMessage;

using HookCommand2 = bool (*)(KbdSectionInfo*, int, int, int, int, HWND);

int FakeRegister(const char* name, void* info) {
  std::string n = name;
  if (n == "-custom_action") {
    g_actions.erase(static_cast<custom_action_register_t*>(info)->idStr);
    return 1;
  }
  if (!n.empty() && n[0] == '-') {
    g_registered.erase(n.substr(1));
    return 1;
  }
  if (n == "custom_action") {
    const auto* a = static_cast<custom_action_register_t*>(info);
    if (a->uniqueSectionId != 0) return 0;
    const int id = kFakeCommandId + int(g_actions.size());
    g_actions[a->idStr] = {id, a->name};
    return id;
  }
  g_registered[n] = info;
  return 1;
}

const char* FakeGetAppVersion() { return "7.99/x64"; }
void FakeShowConsoleMsg(const char*) {}
int FakeShowMessageBox(const char* msg, const char*, int) {
  ++g_messageBoxes;
  g_lastMessage = msg ? msg : "";
  return 1;
}

// Stubs with the exact signatures from reaper_plugin_functions.h (empty project).
int FakeCountTracks(ReaProject*) { return 0; }
int FakeCountSelectedTracks(ReaProject*) { return 0; }
MediaTrack* FakeGetTrack(ReaProject*, int) { return nullptr; }
MediaTrack* FakeGetSelectedTrack(ReaProject*, int) { return nullptr; }
GUID* FakeGetTrackGUID(MediaTrack*) { return nullptr; }
bool FakeGetTrackName(MediaTrack*, char* buf, int sz) { if (sz > 0) buf[0] = 0; return false; }
void FakeGuidToString(const GUID*, char* dest) { dest[0] = 0; }
int FakeGetPlayState() { return 0; }
const char* FakeGetResourcePath() { return "/nonexistent/reaper-resources"; }
ReaProject* FakeEnumProjects(int, char* fn, int sz) {
  if (fn && sz > 0) fn[0] = 0;
  return nullptr;
}
void FakeGetProjectPath(char* buf, int sz) {
  if (buf && sz > 0) buf[0] = 0;
}
double FakeGetCursorPosition() { return 0; }
std::map<std::string, std::string> g_extState;
const char* FakeGetExtState(const char* section, const char* key) {
  static std::string v;
  v = g_extState[std::string(section) + "/" + key];
  return v.c_str();
}
void FakeSetExtState(const char* section, const char* key, const char* value, bool) {
  g_extState[std::string(section) + "/" + key] = value;
}
bool FakeReallocCmdPtr(char**, int*, int) { return false; }
// Sync (M3): an empty project.
int FakeAddProjectMarker2(ReaProject*, bool, double, double, const char*, int, int) { return -1; }
int FakeCountProjectMarkers(ReaProject*, int* m, int* r) { if (m) *m = 0; if (r) *r = 0; return 0; }
int FakeCountTempoTimeSigMarkers(ReaProject*) { return 0; }
bool FakeDeleteProjectMarkerByIndex(ReaProject*, int) { return false; }
bool FakeDeleteTempoTimeSigMarker(ReaProject*, int) { return false; }
void FakeDeleteTrack(MediaTrack*) {}
int FakeEnumProjectMarkers3(ReaProject*, int, bool*, double*, double*, const char**, int*, int*) { return 0; }
MediaTrack* FakeGetMasterTrack(ReaProject*) { return nullptr; }
double FakeGetMediaTrackInfo_Value(MediaTrack*, const char*) { return 0; }
int FakeGetProjectStateChangeCount(ReaProject*) { return 0; }
void FakeGetProjectTimeSignature2(ReaProject*, double* bpm, double* bpi) { *bpm = 120; *bpi = 4; }
bool FakeGetSetMediaTrackInfo_String(MediaTrack*, const char*, char*, bool) { return false; }
bool FakeGetTempoTimeSigMarker(ReaProject*, int, double*, int*, double*, double*, int*, int*, bool*) { return false; }
bool FakeGetTrackStateChunk(MediaTrack*, char*, int, bool) { return false; }
void FakeInsertTrackAtIndex(int, bool) {}
bool FakeIsTrackSelected(MediaTrack*) { return false; }
void FakePreventUIRefresh(int) {}
bool FakeReorderSelectedTracks(int, int) { return false; }
void FakeSetCurrentBPM(ReaProject*, double, bool) {}
bool FakeSetMediaTrackInfo_Value(MediaTrack*, const char*, double) { return false; }
bool FakeSetTempoTimeSigMarker(ReaProject*, int, double, int, double, double, int, int, bool) { return false; }
void FakeSetTrackSelected(MediaTrack*, bool) {}
bool FakeSetTrackStateChunk(MediaTrack*, const char*, bool) { return false; }
void FakeTrackList_AdjustWindows(bool) {}
const char* FakeUndo_CanUndo2(ReaProject*) { return nullptr; }
int FakeUndo_DoUndo2(ReaProject*) { return ++g_nativeUndos, 1; }
int FakeUndo_DoRedo2(ReaProject*) { return ++g_nativeRedos, 1; }
void FakeUpdateArrange() {}
void FakeUpdateTimeline() {}
// Plugins (M7).
int g_enumInstalled = 0;
bool FakeEnumInstalledFX(int index, const char** name, const char** ident) {
  ++g_enumInstalled;
  if (index != 0) return false;
  *name = "JS: Utility/volume";
  *ident = "Utility/volume";
  return true;
}
bool FakeGetUserFileNameForRead(char*, const char*, const char*) { return false; }
void FakeMain_OnCommand(int, int) {}
KbdSectionInfo* FakeSectionFromUniqueID(int) { return nullptr; }
int FakeTrackFX_GetCount(MediaTrack*) { return 0; }
GUID* FakeTrackFX_GetFXGUID(MediaTrack*, int) { return nullptr; }
bool FakeTrackFX_GetFXName(MediaTrack*, int, char* buf, int sz) { if (sz > 0) buf[0] = 0; return false; }
bool FakeTrackFX_GetNamedConfigParm(MediaTrack*, int, const char*, char* buf, int sz) { if (sz > 0) buf[0] = 0; return false; }
int FakeTrackFX_GetRecCount(MediaTrack*) { return 0; }
bool FakeTrackFX_SetNamedConfigParm(MediaTrack*, int, const char*, const char*) { return false; }
bool FakeGetConfigVarString(const char*, char* buf, int sz) { if (sz > 0) buf[0] = 0; return false; }
int FakeKbdEnumerateActions(KbdSectionInfo*, int, const char**) { return 0; }
// Remote rendering (M8).
MediaItem* FakeAddMediaItemToTrack(MediaTrack*) { return nullptr; }
MediaItem_Take* FakeAddTakeToMediaItem(MediaItem*) { return nullptr; }
int FakeCountTrackMediaItems(MediaTrack*) { return 0; }
bool FakeDeleteTrackMediaItem(MediaTrack*, MediaItem*) { return false; }
double FakeGetProjectLength(ReaProject*) { return 0; }
double FakeGetSetProjectInfo(ReaProject*, const char*, double, bool) { return 0; }
bool FakeGetSetProjectInfo_String(ReaProject*, const char*, char* buf, bool set) {
  if (!set && buf) buf[0] = 0;
  return false;
}
MediaItem* FakeGetTrackMediaItem(MediaTrack*, int) { return nullptr; }
PCM_source* FakePCM_Source_CreateFromFile(const char*) { return nullptr; }
void FakePCM_Source_Destroy(PCM_source*) {}
bool FakeSetMediaItemInfo_Value(MediaItem*, const char*, double) { return false; }
bool FakeSetMediaItemTake_Source(MediaItem_Take*, PCM_source*) { return false; }

void* FakeGetFunc(const char* name) {
  static const std::map<std::string, void*> funcs = {
      {"plugin_register", reinterpret_cast<void*>(&FakeRegister)},
      {"GetAppVersion", reinterpret_cast<void*>(&FakeGetAppVersion)},
      {"ShowConsoleMsg", reinterpret_cast<void*>(&FakeShowConsoleMsg)},
      {"ShowMessageBox", reinterpret_cast<void*>(&FakeShowMessageBox)},
      {"CountTracks", reinterpret_cast<void*>(&FakeCountTracks)},
      {"CountSelectedTracks", reinterpret_cast<void*>(&FakeCountSelectedTracks)},
      {"GetTrack", reinterpret_cast<void*>(&FakeGetTrack)},
      {"GetSelectedTrack", reinterpret_cast<void*>(&FakeGetSelectedTrack)},
      {"GetTrackGUID", reinterpret_cast<void*>(&FakeGetTrackGUID)},
      {"GetTrackName", reinterpret_cast<void*>(&FakeGetTrackName)},
      {"guidToString", reinterpret_cast<void*>(&FakeGuidToString)},
      {"GetPlayState", reinterpret_cast<void*>(&FakeGetPlayState)},
      {"GetResourcePath", reinterpret_cast<void*>(&FakeGetResourcePath)},
      {"EnumProjects", reinterpret_cast<void*>(&FakeEnumProjects)},
      {"GetProjectPath", reinterpret_cast<void*>(&FakeGetProjectPath)},
      {"GetCursorPosition", reinterpret_cast<void*>(&FakeGetCursorPosition)},
      {"GetExtState", reinterpret_cast<void*>(&FakeGetExtState)},
      {"SetExtState", reinterpret_cast<void*>(&FakeSetExtState)},
      {"realloc_cmd_ptr", reinterpret_cast<void*>(&FakeReallocCmdPtr)},
      {"AddProjectMarker2", reinterpret_cast<void*>(&FakeAddProjectMarker2)},
      {"CountProjectMarkers", reinterpret_cast<void*>(&FakeCountProjectMarkers)},
      {"CountTempoTimeSigMarkers", reinterpret_cast<void*>(&FakeCountTempoTimeSigMarkers)},
      {"DeleteProjectMarkerByIndex", reinterpret_cast<void*>(&FakeDeleteProjectMarkerByIndex)},
      {"DeleteTempoTimeSigMarker", reinterpret_cast<void*>(&FakeDeleteTempoTimeSigMarker)},
      {"DeleteTrack", reinterpret_cast<void*>(&FakeDeleteTrack)},
      {"EnumProjectMarkers3", reinterpret_cast<void*>(&FakeEnumProjectMarkers3)},
      {"GetMasterTrack", reinterpret_cast<void*>(&FakeGetMasterTrack)},
      {"GetMediaTrackInfo_Value", reinterpret_cast<void*>(&FakeGetMediaTrackInfo_Value)},
      {"GetProjectStateChangeCount", reinterpret_cast<void*>(&FakeGetProjectStateChangeCount)},
      {"GetProjectTimeSignature2", reinterpret_cast<void*>(&FakeGetProjectTimeSignature2)},
      {"GetSetMediaTrackInfo_String", reinterpret_cast<void*>(&FakeGetSetMediaTrackInfo_String)},
      {"GetTempoTimeSigMarker", reinterpret_cast<void*>(&FakeGetTempoTimeSigMarker)},
      {"GetTrackStateChunk", reinterpret_cast<void*>(&FakeGetTrackStateChunk)},
      {"InsertTrackAtIndex", reinterpret_cast<void*>(&FakeInsertTrackAtIndex)},
      {"IsTrackSelected", reinterpret_cast<void*>(&FakeIsTrackSelected)},
      {"PreventUIRefresh", reinterpret_cast<void*>(&FakePreventUIRefresh)},
      {"ReorderSelectedTracks", reinterpret_cast<void*>(&FakeReorderSelectedTracks)},
      {"SetCurrentBPM", reinterpret_cast<void*>(&FakeSetCurrentBPM)},
      {"SetMediaTrackInfo_Value", reinterpret_cast<void*>(&FakeSetMediaTrackInfo_Value)},
      {"SetTempoTimeSigMarker", reinterpret_cast<void*>(&FakeSetTempoTimeSigMarker)},
      {"SetTrackSelected", reinterpret_cast<void*>(&FakeSetTrackSelected)},
      {"SetTrackStateChunk", reinterpret_cast<void*>(&FakeSetTrackStateChunk)},
      {"TrackList_AdjustWindows", reinterpret_cast<void*>(&FakeTrackList_AdjustWindows)},
      {"Undo_CanUndo2", reinterpret_cast<void*>(&FakeUndo_CanUndo2)},
      {"Undo_DoUndo2", reinterpret_cast<void*>(&FakeUndo_DoUndo2)},
      {"Undo_DoRedo2", reinterpret_cast<void*>(&FakeUndo_DoRedo2)},
      {"UpdateArrange", reinterpret_cast<void*>(&FakeUpdateArrange)},
      {"UpdateTimeline", reinterpret_cast<void*>(&FakeUpdateTimeline)},
      {"EnumInstalledFX", reinterpret_cast<void*>(&FakeEnumInstalledFX)},
      {"GetUserFileNameForRead", reinterpret_cast<void*>(&FakeGetUserFileNameForRead)},
      {"Main_OnCommand", reinterpret_cast<void*>(&FakeMain_OnCommand)},
      {"SectionFromUniqueID", reinterpret_cast<void*>(&FakeSectionFromUniqueID)},
      {"TrackFX_GetCount", reinterpret_cast<void*>(&FakeTrackFX_GetCount)},
      {"TrackFX_GetFXGUID", reinterpret_cast<void*>(&FakeTrackFX_GetFXGUID)},
      {"TrackFX_GetFXName", reinterpret_cast<void*>(&FakeTrackFX_GetFXName)},
      {"TrackFX_GetNamedConfigParm", reinterpret_cast<void*>(&FakeTrackFX_GetNamedConfigParm)},
      {"TrackFX_GetRecCount", reinterpret_cast<void*>(&FakeTrackFX_GetRecCount)},
      {"TrackFX_SetNamedConfigParm", reinterpret_cast<void*>(&FakeTrackFX_SetNamedConfigParm)},
      {"get_config_var_string", reinterpret_cast<void*>(&FakeGetConfigVarString)},
      {"kbd_enumerateActions", reinterpret_cast<void*>(&FakeKbdEnumerateActions)},
      {"AddMediaItemToTrack", reinterpret_cast<void*>(&FakeAddMediaItemToTrack)},
      {"AddTakeToMediaItem", reinterpret_cast<void*>(&FakeAddTakeToMediaItem)},
      {"CountTrackMediaItems", reinterpret_cast<void*>(&FakeCountTrackMediaItems)},
      {"DeleteTrackMediaItem", reinterpret_cast<void*>(&FakeDeleteTrackMediaItem)},
      {"GetProjectLength", reinterpret_cast<void*>(&FakeGetProjectLength)},
      {"GetSetProjectInfo", reinterpret_cast<void*>(&FakeGetSetProjectInfo)},
      {"GetSetProjectInfo_String", reinterpret_cast<void*>(&FakeGetSetProjectInfo_String)},
      {"GetTrackMediaItem", reinterpret_cast<void*>(&FakeGetTrackMediaItem)},
      {"PCM_Source_CreateFromFile", reinterpret_cast<void*>(&FakePCM_Source_CreateFromFile)},
      {"PCM_Source_Destroy", reinterpret_cast<void*>(&FakePCM_Source_Destroy)},
      {"SetMediaItemInfo_Value", reinterpret_cast<void*>(&FakeSetMediaItemInfo_Value)},
      {"SetMediaItemTake_Source", reinterpret_cast<void*>(&FakeSetMediaItemTake_Source)},
  };
  auto it = funcs.find(name);
  return it == funcs.end() ? nullptr : it->second;  // e.g. no ReaImGui installed
}

using EntryFn = int (*)(REAPER_PLUGIN_HINSTANCE, reaper_plugin_info_t*);

EntryFn LoadEntry(const char* path) {
#ifdef _WIN32
  HMODULE mod = LoadLibraryA(path);
  if (!mod) return nullptr;
  return reinterpret_cast<EntryFn>(GetProcAddress(mod, REAPER_PLUGIN_ENTRYPOINT_NAME));
#else
  void* mod = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!mod) {
    std::fprintf(stderr, "dlopen: %s\n", dlerror());
    return nullptr;
  }
  return reinterpret_cast<EntryFn>(dlsym(mod, REAPER_PLUGIN_ENTRYPOINT_NAME));
#endif
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <extension library>\n", argv[0]);
    return 2;
  }
  EntryFn entry = LoadEntry(argv[1]);
  if (!entry) {
    std::fprintf(stderr, "could not load %s or find %s\n", argv[1], REAPER_PLUGIN_ENTRYPOINT_NAME);
    return 1;
  }

  // Wrong caller version must be refused.
  reaper_plugin_info_t badRec{};
  badRec.caller_version = REAPER_PLUGIN_VERSION - 1;
  badRec.Register = &FakeRegister;
  badRec.GetFunc = &FakeGetFunc;
  EXPECT(entry(nullptr, &badRec) == 0);
  EXPECT(g_registered.empty());

  // Normal load.
  reaper_plugin_info_t rec{};
  rec.caller_version = REAPER_PLUGIN_VERSION;
  rec.Register = &FakeRegister;
  rec.GetFunc = &FakeGetFunc;
  EXPECT(entry(nullptr, &rec) == 1);

  EXPECT(g_actions.size() == 5);
  EXPECT(g_actions["REACOLLAB_SHOW_PLUGINS"].second == "ReaCollab: Show plugins");
  EXPECT(g_actions["REACOLLAB_SHOW_WINDOW"].second == "ReaCollab: Show window");
  EXPECT(g_actions["REACOLLAB_SHOW_HISTORY"].second == "ReaCollab: Show history");
  EXPECT(g_actions["REACOLLAB_UNDO"].second == "ReaCollab: Undo");
  EXPECT(g_actions["REACOLLAB_REDO"].second == "ReaCollab: Redo");
  const int showWindow = g_actions["REACOLLAB_SHOW_WINDOW"].first;
  EXPECT(g_registered.count("hookcommand2") == 1);
  EXPECT(g_registered.count("timer") == 1);
  EXPECT(g_registered.count("csurf_inst") == 1);
  EXPECT(g_registered.count("API_ReaCollab_Connect") == 1);
  EXPECT(g_registered.count("APIvararg_ReaCollab_GetStatus") == 1);

  // A few timer ticks while disconnected must be harmless.
  if (g_registered.count("timer")) {
    auto timer = reinterpret_cast<void (*)()>(g_registered["timer"]);
    for (int i = 0; i < 3; ++i) timer();
  }

  // Script API: status JSON while disconnected.
  if (g_registered.count("API_ReaCollab_GetStatus")) {
    auto getStatus = reinterpret_cast<bool (*)(char*, int)>(g_registered["API_ReaCollab_GetStatus"]);
    char buf[4096];
    EXPECT(!getStatus(buf, sizeof(buf)));
    EXPECT(std::string(buf).find("\"state\":\"disconnected\"") != std::string::npos);
    EXPECT(std::string(buf).find("\"renders\":[]") != std::string::npos);
  }
  if (g_registered.count("API_ReaCollab_Connect")) {
    auto connect = reinterpret_cast<const char* (*)(const char*, const char*, const char*, const char*, bool)>(
        g_registered["API_ReaCollab_Connect"]);
    EXPECT(std::string(connect("", "s", "u", "p", false)).find("server") != std::string::npos);
  }

  if (g_registered.count("hookcommand2")) {
    auto hook = reinterpret_cast<HookCommand2>(g_registered["hookcommand2"]);
    KbdSectionInfo mainSection{};
    mainSection.uniqueID = 0;
    KbdSectionInfo midiSection{};
    midiSection.uniqueID = 32060;

    EXPECT(!hook(&mainSection, kFakeCommandId + 100, 0, 0, 0, nullptr));  // other action
    EXPECT(!hook(&midiSection, showWindow, 0, 0, 0, nullptr));            // other section
    EXPECT(g_messageBoxes == 0);

    // Without ReaImGui the action explains how to install it.
    EXPECT(hook(&mainSection, showWindow, 0, 0, 0, nullptr));
    EXPECT(g_messageBoxes == 1);
    EXPECT(g_lastMessage.find("ReaImGui") != std::string::npos);

    // Outside of a session, ReaCollab: Undo/Redo are REAPER's undo/redo.
    EXPECT(hook(&mainSection, g_actions["REACOLLAB_UNDO"].first, 0, 0, 0, nullptr));
    EXPECT(hook(&mainSection, g_actions["REACOLLAB_REDO"].first, 0, 0, 0, nullptr));
    EXPECT(g_nativeUndos == 1 && g_nativeRedos == 1);
  }

  // Unload must unregister everything.
  EXPECT(entry(nullptr, nullptr) == 0);
  EXPECT(g_registered.empty());
  EXPECT(g_actions.empty());

  std::printf("%s\n", g_failures == 0 ? "host test passed" : "host test FAILED");
  return g_failures == 0 ? 0 : 1;
}
