#pragma once

// Plugin data files (ARCHITECTURE.md §12.4): files such as samples or impulse responses whose
// path a plugin keeps in its own state.
//
// The user registers them per FX. A registration names the FX (its FXID), the file's content
// hash and name, and the path as it appears in the plugin's state on this machine. The
// registrations of a track are kept in the track's P_EXT:reacollab_fxfiles and travel in its
// sync state as one line `RCFXFILES <value>` (Attach / Value). The plugin state itself is
// synced as it is; the receiving side downloads the files and then replaces the sender's path
// in the plugin state by its own (RewritePath), through REAPER's FX API.

#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace reacollab::fxfiles {

inline constexpr const char* kExtKey = "P_EXT:reacollab_fxfiles";
inline constexpr const char* kStateTag = "RCFXFILES";

struct Entry {
  std::string fx;        // FX GUID "{...}"
  std::string hash;      // SHA-256 of the file
  std::string fileName;  // for the local copy and for people
  std::string path;      // as it appears in the plugin's state on the machine that wrote it
  bool operator==(const Entry&) const = default;
};

// One line without blanks or quotes: "v1;<fx>|<hash>|<name>|<path>;..." (percent-encoded
// fields). Empty for no entries. Parse skips malformed entries.
std::string Format(const std::vector<Entry>& entries);
std::vector<Entry> Parse(std::string_view value);

// Puts `RCFXFILES <value>` into a normalized track state, before its closing '>' (replacing
// an existing line). An empty value removes the line.
std::string Attach(std::string_view state, std::string_view value);
// The RCFXFILES value of a state ("" when there is none).
std::string Value(std::string_view state);
// Registered files of a state: hash -> file name.
std::map<std::string, std::string> Refs(std::string_view state);

// Strings in plugin data that look like file paths and exist (exists() is asked): UTF-8 and
// UTF-16LE text runs inside binary data, also JSON- or XML-escaped. Sorted, unique.
std::vector<std::string> FindPaths(std::string_view data, const std::function<bool(const std::string&)>& exists);

enum class RewriteStatus {
  Ok,           // replaced (data holds the result)
  NotFound,     // the path does not occur
  Unsupported,  // it occurs, but in a binary layout that cannot be changed safely
};
struct Rewrite {
  RewriteStatus status = RewriteStatus::NotFound;
  std::string data;
};

// Replaces every occurrence of `from` by `to` where that is known to be safe:
//  - the data is text (UTF-8, or UTF-16LE with optional BOM; trailing NULs allowed), also in
//    JSON- or XML-escaped form;
//  - JUCE binary XML (copyXmlToBinary: "VC2!", 32-bit size, XML, NUL) at the start: the XML is
//    rewritten and the size fixed; what follows the XML is kept.
// Other binary data has unknown length fields around the path: Unsupported.
Rewrite RewritePath(std::string_view data, const std::string& from, const std::string& to);

// The path occurs in the data (any of the forms above, UTF-8 or UTF-16LE).
bool Contains(std::string_view data, const std::string& path);

}  // namespace reacollab::fxfiles
