#pragma once

// Plugins in sync states and in manifests (ARCHITECTURE.md §12.1, §12.2, §12.6).
//
// A track state lists its FX as blocks in <FXCHAIN> (and <FXCHAIN_REC>), e.g.
//   <VST "VST3: Pro-Q 3 (FabFilter)" "FabFilter Pro-Q 3.vst3" 0 "" 1903114291{...} ""
//   <CLAP "CLAP: Surge XT (Surge Synth Team)" org.surge-synth-team.surge-xt ""
//   <JS utility/volume ""
// followed by `FXID {GUID}`. A manifest lists what REAPER has installed (EnumInstalledFX:
// a name such as "VST3: Pro-Q 3 (FabFilter)" and an identifier). Both are matched by format
// and by name, file or identifier, as the same plugin has a different file name or path on
// another OS.

#include <string>
#include <string_view>
#include <vector>

#include "core/protocol.h"

namespace reacollab::plugins {

// One FX of a track state.
struct FxUse {
  std::string format;  // VST, VST3, CLAP, AU, JS, LV2, DX
  std::string name;    // without the prefix ("Pro-Q 3 (FabFilter)"); JS: the path
  std::string file;    // VST: the file/bundle name; CLAP: its id; JS: the path
  std::string guid;    // FXID; may be empty
  bool instrument = false;

  // "VST3: Pro-Q 3 (FabFilter)"
  std::string Display() const;
  bool operator==(const FxUse&) const = default;
};

std::vector<FxUse> ParseFx(std::string_view trackState);

// "VST3i: Foo (Bar)" -> format VST3, instrument, name "Foo (Bar)". Unknown prefixes give an
// empty format.
struct ParsedName {
  std::string format;
  std::string name;
  bool instrument = false;
};
ParsedName ParseName(std::string_view prefixedName);

// A manifest entry from what REAPER lists as installed.
proto::PluginEntry EntryFromInstalled(std::string_view name, std::string_view ident);

// The same plugin? Format must match; then the name, the file (without folder and extension)
// or, for CLAP and JS, the identifier.
bool Matches(const FxUse& use, const proto::PluginEntry& e);
const proto::PluginEntry* Find(const std::vector<proto::PluginEntry>& manifest, const FxUse& use);

// A JSFX path as used to compare them: lower case, '/', without ".jsfx".
std::string JsKey(std::string_view path);

// File name without folders and plugin extensions, lower case: "C:\VST\Foo.vst3" -> "foo".
std::string FileKey(std::string_view path);

// This build: "windows" | "macos" | "linux", "x86_64" | "arm64" | "x86".
const char* Platform();
const char* Arch();

// Can a package built on platform/arch run here? JSFX run everywhere.
bool Compatible(std::string_view format, std::string_view platform, std::string_view arch);
// Why not (for the UI); empty when compatible.
std::string IncompatibleReason(std::string_view format, std::string_view platform, std::string_view arch);

}  // namespace reacollab::plugins
