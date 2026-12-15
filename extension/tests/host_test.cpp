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
custom_action_register_t g_action{};
int g_messageBoxes = 0;
std::string g_lastMessage;

using HookCommand2 = bool (*)(KbdSectionInfo*, int, int, int, int, HWND);

int FakeRegister(const char* name, void* info) {
  std::string n = name;
  if (!n.empty() && n[0] == '-') {
    g_registered.erase(n.substr(1));
    return 1;
  }
  g_registered[n] = info;
  if (n == "custom_action") {
    g_action = *static_cast<custom_action_register_t*>(info);
    return kFakeCommandId;
  }
  return 1;
}

const char* FakeGetAppVersion() { return "7.99/x64"; }
void FakeShowConsoleMsg(const char*) {}
int FakeShowMessageBox(const char* msg, const char*, int) {
  ++g_messageBoxes;
  g_lastMessage = msg ? msg : "";
  return 1;
}

void* FakeGetFunc(const char* name) {
  if (!std::strcmp(name, "plugin_register")) return reinterpret_cast<void*>(&FakeRegister);
  if (!std::strcmp(name, "GetAppVersion")) return reinterpret_cast<void*>(&FakeGetAppVersion);
  if (!std::strcmp(name, "ShowConsoleMsg")) return reinterpret_cast<void*>(&FakeShowConsoleMsg);
  if (!std::strcmp(name, "ShowMessageBox")) return reinterpret_cast<void*>(&FakeShowMessageBox);
  return nullptr;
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

  EXPECT(g_registered.count("custom_action") == 1);
  EXPECT(g_action.uniqueSectionId == 0);
  EXPECT(g_action.idStr && std::string(g_action.idStr) == "REACOLLAB_SHOW_WINDOW");
  EXPECT(g_action.name && std::string(g_action.name) == "ReaCollab: Show window");
  EXPECT(g_registered.count("hookcommand2") == 1);

  if (g_registered.count("hookcommand2")) {
    auto hook = reinterpret_cast<HookCommand2>(g_registered["hookcommand2"]);
    KbdSectionInfo mainSection{};
    mainSection.uniqueID = 0;
    KbdSectionInfo midiSection{};
    midiSection.uniqueID = 32060;

    EXPECT(!hook(&mainSection, kFakeCommandId + 1, 0, 0, 0, nullptr));  // other action
    EXPECT(!hook(&midiSection, kFakeCommandId, 0, 0, 0, nullptr));      // other section
    EXPECT(g_messageBoxes == 0);

    EXPECT(hook(&mainSection, kFakeCommandId, 0, 0, 0, nullptr));
    EXPECT(g_messageBoxes == 1);
    EXPECT(g_lastMessage.find("ReaCollab") != std::string::npos);
  }

  // Unload must unregister everything.
  EXPECT(entry(nullptr, nullptr) == 0);
  EXPECT(g_registered.empty());

  std::printf("%s\n", g_failures == 0 ? "host test passed" : "host test FAILED");
  return g_failures == 0 ? 0 : 1;
}
