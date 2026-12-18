#include "net/plugin_files.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <sstream>

#include <nlohmann/json.hpp>

#include "core/media.h"
#include "core/sha256.h"
#include "net/fs_util.h"
#include "net/zip.h"

namespace reacollab::net {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool IsPluginExt(const std::string& ext) {
  static const std::set<std::string> kExt = {".dll", ".vst3", ".vst", ".clap", ".component", ".so", ".lv2", ".dylib"};
  return kExt.count(Lower(ext)) > 0;
}

std::string ReadSmall(const fs::path& p, size_t limit = 1u << 20) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return {};
  std::string s(limit, '\0');
  f.read(s.data(), std::streamsize(limit));
  s.resize(size_t(std::max<std::streamsize>(f.gcount(), 0)));
  return s;
}

// The string value after `key` in JSON-like text: "Version": "1.2.3".
std::string JsonString(const std::string& text, const std::string& key) {
  size_t k = text.find("\"" + key + "\"");
  if (k == std::string::npos) return {};
  size_t colon = text.find(':', k);
  size_t q1 = colon == std::string::npos ? std::string::npos : text.find('"', colon);
  size_t q2 = q1 == std::string::npos ? std::string::npos : text.find('"', q1 + 1);
  if (q2 == std::string::npos || q2 - q1 > 64) return {};
  return text.substr(q1 + 1, q2 - q1 - 1);
}

std::string PlistString(const std::string& text, const std::string& key) {
  size_t k = text.find("<key>" + key + "</key>");
  if (k == std::string::npos) return {};
  size_t s = text.find("<string>", k);
  size_t e = s == std::string::npos ? std::string::npos : text.find("</string>", s);
  if (e == std::string::npos || e - s > 80) return {};
  return text.substr(s + 8, e - s - 8);
}

std::string RandomSuffix() {
  std::random_device rd;
  std::ostringstream o;
  o << std::hex << rd() << rd();
  return o.str();
}

bool SameContent(const fs::path& file, zip::Reader& r, const zip::Entry& e) {
  std::error_code ec;
  if (!fs::is_regular_file(file, ec) || fs::file_size(file, ec) != e.usize || e.usize > (64u << 20)) return false;
  std::string a;
  if (!r.ReadData(e, a, 64u << 20)) return false;
  return ReadSmall(file, size_t(e.usize) + 1) == a;
}

// Joins and checks that a symlink target stays inside `root` (lexically).
bool LinkInside(const std::string& entryRel, const std::string& target) {
  if (target.empty() || target[0] == '/' || target.find(':') != std::string::npos || target.find('\\') != std::string::npos)
    return false;
  const fs::path joined = (fs::path(entryRel).parent_path() / fs::path(target)).lexically_normal();
  const std::string g = joined.generic_string();
  return !g.empty() && g != ".." && g.rfind("../", 0) != 0 && !joined.is_absolute();
}

}  // namespace

// ---------------------------------------------------------------------------
// Finding plugins
// ---------------------------------------------------------------------------

std::map<std::string, std::string> IndexPluginFolders(const std::vector<std::string>& dirs) {
  std::map<std::string, std::string> out;
  size_t visited = 0;
  for (const auto& d : dirs) {
    std::error_code ec;
    const fs::path root = P(d);
    if (d.empty() || !fs::is_directory(root, ec)) continue;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end && visited < 200000; it.increment(ec), ++visited) {
      const fs::path& p = it->path();
      if (it.depth() > 6) {
        it.disable_recursion_pending();
        continue;
      }
      if (!IsPluginExt(p.extension().string())) continue;
      out.emplace(Lower(U8(p.filename())), U8(p));
      if (it->is_directory(ec)) it.disable_recursion_pending();  // a bundle
    }
  }
  return out;
}

std::vector<proto::PluginEntry> FindJsEffects(const std::string& effectsDir) {
  std::vector<proto::PluginEntry> out;
  std::error_code ec;
  const fs::path root = P(effectsDir);
  if (effectsDir.empty() || !fs::is_directory(root, ec)) return out;
  size_t visited = 0;
  fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
  for (; !ec && it != end && visited < 50000; it.increment(ec), ++visited) {
    const fs::path& p = it->path();
    const std::string fileName = U8(p.filename());
    if (it->is_directory(ec)) {
      if (it.depth() >= 6 || (!fileName.empty() && fileName[0] == '.')) it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(ec) || Lower(U8(p.extension())) == ".jsfx-inc") continue;
    if (it->file_size(ec) > (4u << 20)) continue;  // samples, images and other data
    std::ifstream f(p, std::ios::binary);
    std::string head(16384, '\0');
    f.read(head.data(), std::streamsize(head.size()));
    head.resize(size_t(f.gcount()));
    std::string desc;
    bool found = false;
    for (size_t pos = 0; pos < head.size() && !found;) {
      size_t nl = head.find('\n', pos);
      if (nl == std::string::npos) nl = head.size();
      std::string line = head.substr(pos, nl - pos);
      pos = nl + 1;
      if (line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);  // UTF-8 BOM
      const size_t start = line.find_first_not_of(" \t");
      if (start == std::string::npos || line.compare(start, 5, "desc:") != 0) continue;
      desc = line.substr(start + 5);
      while (!desc.empty() && (desc.back() == '\r' || desc.back() == ' ' || desc.back() == '\t')) desc.pop_back();
      desc.erase(0, std::min(desc.find_first_not_of(" \t"), desc.size()));
      found = true;
    }
    if (!found) continue;
    proto::PluginEntry e;
    e.format = "JS";
    e.ident = Generic(p.lexically_relative(root));
    e.file = e.ident;
    e.name = desc.empty() ? e.ident : desc;
    out.push_back(std::move(e));
  }
  return out;
}

std::string ResolvePluginPath(const proto::PluginEntry& e, const std::map<std::string, std::string>& index,
                              const std::string& effectsDir) {
  std::error_code ec;
  if (e.format == "JS") {
    const std::string rel = e.ident.empty() ? e.file : e.ident;
    if (rel.empty() || effectsDir.empty()) return {};
    for (const auto& cand : {rel, rel + ".jsfx"}) {
      const fs::path p = P(effectsDir) / P(cand);
      if (fs::is_regular_file(p, ec)) return U8(p);
    }
    return {};
  }
  std::string id = e.ident;
  if (const size_t lt = id.find('<'); lt != std::string::npos) id.resize(lt);
  const bool absolute = (!id.empty() && id[0] == '/') || (id.size() > 2 && id[1] == ':');
  if (absolute && fs::exists(P(id), ec)) return id;
  for (const auto& name : {e.file, media::BaseName(id)}) {
    if (name.empty()) continue;
    if (auto it = index.find(Lower(name)); it != index.end()) return it->second;
  }
  // CLAP idents are plug-in ids, not files; bundles are usually named after the plug-in:
  // "Surge XT (Surge Synth Team)" -> "surge xt.clap".
  std::string base = Lower(e.name);
  if (const size_t paren = base.rfind(" ("); paren != std::string::npos && base.back() == ')') base.resize(paren);
  static const std::map<std::string, std::vector<std::string>> kExts = {
      {"CLAP", {".clap"}}, {"VST3", {".vst3"}}, {"VST", {".dll", ".vst", ".so"}}, {"AU", {".component"}}, {"LV2", {".lv2"}}};
  if (auto ext = kExts.find(e.format); ext != kExts.end() && !base.empty())
    for (const auto& x : ext->second)
      if (auto it = index.find(base + x); it != index.end()) return it->second;
  return {};
}

std::string ReadPluginVersion(const std::string& path) {
  std::error_code ec;
  const fs::path p = P(path);
  if (!fs::is_directory(p, ec)) return {};
  if (auto v = JsonString(ReadSmall(p / "Contents" / "Resources" / "moduleinfo.json"), "Version"); !v.empty()) return v;
  const std::string plist = ReadSmall(p / "Contents" / "Info.plist");
  if (auto v = PlistString(plist, "CFBundleShortVersionString"); !v.empty()) return v;
  return PlistString(plist, "CFBundleVersion");
}

std::vector<PackItem> PluginItems(const proto::PluginEntry& e, const std::string& path, const std::string& effectsDir) {
  std::vector<PackItem> out;
  if (path.empty()) return out;
  if (e.format != "JS") {
    out.push_back({path, U8(P(path).filename())});
    return out;
  }
  // JSFX: the file and what it imports, named by their path below the Effects folder.
  const fs::path root = P(effectsDir).lexically_normal();
  std::set<std::string> seen;
  std::vector<fs::path> todo{P(path).lexically_normal()};
  while (!todo.empty() && out.size() < 100) {
    const fs::path f = todo.back();
    todo.pop_back();
    std::error_code ec;
    const fs::path rel = f.lexically_relative(root);
    const std::string relName = Generic(rel);
    if (rel.empty() || relName.rfind("..", 0) == 0 || !fs::is_regular_file(f, ec) || !seen.insert(relName).second) continue;
    out.push_back({U8(f), relName});
    std::istringstream lines(ReadSmall(f));
    for (std::string line; std::getline(lines, line);) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
      size_t s = line.find_first_not_of(" \t");
      if (s == std::string::npos || line.compare(s, 7, "import ") != 0) continue;
      std::string name = line.substr(s + 7);
      name.erase(0, name.find_first_not_of(" \t"));
      if (name.empty()) continue;
      for (const auto& base : {f.parent_path(), root}) {
        const fs::path cand = base / P(name);
        if (fs::is_regular_file(cand, ec)) {
          todo.push_back(cand.lexically_normal());
          break;
        }
      }
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Packing and installing
// ---------------------------------------------------------------------------

std::optional<Packed> PackPlugin(const PackJob& j, const std::string& workDir, const std::string& job, std::string& error) {
  std::error_code ec;
  fs::create_directories(P(workDir), ec);
  const std::string base = media::SafeName(job);
  const std::string part = U8(P(workDir) / P(base + ".zip.part"));
  const std::string dest = U8(P(workDir) / P(base + ".zip"));
  zip::Writer w;
  json info{{"format", j.plugin.format}, {"name", j.plugin.name}, {"version", j.plugin.version},
            {"items", json::array()}, {"extras", json::array()}};
  const uint64_t limit = j.maxSize ? j.maxSize : zip::kMaxArchive;
  bool ok = w.Open(part);
  for (const auto& item : j.items) {
    if (!ok) break;
    ok = w.AddTree(item.path, "plugin/" + item.name, limit);
    info["items"].push_back(item.name);
  }
  for (const auto& extra : j.extras) {
    if (!ok) break;
    const std::string name = media::SafeName(media::BaseName(extra));
    ok = w.AddTree(extra, "extra/" + name, limit);
    info["extras"].push_back(name);
  }
  if (ok) ok = w.AddData(kPackageInfo, info.dump(2, ' ', false, json::error_handler_t::replace));
  if (ok) ok = w.Close();
  if (!ok) {
    error = w.Error();
    w.Close();  // closes the file even after an error, so it can be removed (Windows)
    fs::remove(P(part), ec);
    return std::nullopt;
  }
  fs::remove(P(dest), ec);
  fs::rename(P(part), P(dest), ec);
  if (ec) {
    error = "cannot write " + dest;
    return std::nullopt;
  }
  Sha256 h;
  std::ifstream f(P(dest), std::ios::binary);
  std::vector<char> buf(1 << 20);
  uint64_t size = 0;
  while (f) {
    f.read(buf.data(), std::streamsize(buf.size()));
    if (f.gcount() > 0) {
      h.Update(buf.data(), size_t(f.gcount()));
      size += uint64_t(f.gcount());
    }
  }
  return Packed{h.FinalHex(), size, dest};
}

bool InstallPackage(const std::string& zipPath, const proto::PluginPackage& p, const InstallTargets& t,
                    std::string& message) {
  zip::Reader r;
  if (!r.Open(zipPath)) {
    message = r.Error();
    return false;
  }
  const zip::Entry* infoEntry = nullptr;
  uint64_t total = 0;
  for (const auto& e : r.Entries()) {
    if (e.name == kPackageInfo) {
      infoEntry = &e;
      continue;
    }
    if (!zip::SafeEntryName(e.name) || (e.name.rfind("plugin/", 0) != 0 && e.name.rfind("extra/", 0) != 0)) {
      message = "the package contains an unexpected file: " + e.name;
      return false;
    }
    total += e.usize;
  }
  if (!infoEntry) {
    message = "not a ReaCollab plugin package";
    return false;
  }
  if (t.maxUnpacked && total > t.maxUnpacked) {
    message = "the package unpacks to more than the size limit";
    return false;
  }
  std::string infoText;
  if (!r.ReadData(*infoEntry, infoText)) {
    message = r.Error();
    return false;
  }
  const json info = json::parse(infoText, nullptr, false);
  if (!info.is_object() || info.value("format", "") != p.format) {
    message = "the package does not match the offer";
    return false;
  }
  std::vector<std::string> items;
  if (auto it = info.find("items"); it != info.end() && it->is_array())
    for (const auto& i : *it)
      if (i.is_string()) items.push_back(i.get<std::string>());
  for (const auto& item : items)
    if (!zip::SafeEntryName(item)) {
      message = "the package names an unsafe path: " + item;
      return false;
    }
  auto folderIt = t.folders.find(p.format);
  if (folderIt == t.folders.end() || folderIt->second.empty()) {
    message = "no install folder is set for " + p.format + " plug-ins";
    return false;
  }
  const fs::path folder = P(folderIt->second);
  std::error_code ec;
  fs::create_directories(folder, ec);

  // Nothing is replaced. An identical JSFX file is simply already there.
  std::set<std::string> skip;
  for (const auto& item : items) {
    const fs::path dest = folder / P(item);
    if (!fs::exists(fs::symlink_status(dest, ec))) continue;
    const zip::Entry* e = nullptr;
    for (const auto& x : r.Entries())
      if (x.name == "plugin/" + item) e = &x;
    if (p.format == "JS" && e && !e->IsDir() && SameContent(dest, r, *e)) {
      skip.insert(item);
      continue;
    }
    message = "already exists: " + U8(dest);
    return false;
  }

  const fs::path tmp = folder / P(".reacollab-install-" + RandomSuffix());
  auto cleanup = [&] { fs::remove_all(tmp, ec); };
  fs::create_directories(tmp, ec);
  if (ec) {
    message = "cannot write to " + U8(folder);
    return false;
  }
  const std::string extrasDir = t.extrasFolder.empty() ? std::string() : U8(P(t.extrasFolder) / P(media::SafeName(p.name)));
  bool anyExtra = false;
  for (const auto& e : r.Entries()) {
    if (&e == infoEntry) continue;
    const bool extra = e.name.rfind("extra/", 0) == 0;
    std::string rel = e.name.substr(extra ? 6 : 7);
    if (!rel.empty() && rel.back() == '/') rel.pop_back();
    if (rel.empty()) continue;
    fs::path dest;
    if (extra) {
      if (extrasDir.empty()) continue;
      dest = P(extrasDir) / P(rel);
      if (fs::exists(fs::symlink_status(dest, ec)) && !e.IsDir()) continue;  // keep what is there
      anyExtra = true;
    } else {
      dest = tmp / P(rel);
    }
    if (e.IsDir()) {
      fs::create_directories(dest, ec);
      continue;
    }
    fs::create_directories(dest.parent_path(), ec);
    if (e.IsSymlink()) {
#ifndef _WIN32
      std::string target;
      if (!r.ReadData(e, target, 4096) || !LinkInside(rel, target)) {
        message = "the package contains an unsafe link: " + e.name;
        cleanup();
        return false;
      }
      fs::create_symlink(P(target), dest, ec);
      if (ec) {
        message = "cannot create a link in " + U8(dest.parent_path());
        cleanup();
        return false;
      }
#endif
      continue;
    }
    if (!r.ExtractFile(e, U8(dest))) {
      message = r.Error();
      cleanup();
      return false;
    }
#ifndef _WIN32
    if (const uint32_t perms = e.mode & 0777)
      fs::permissions(dest, fs::perms(perms), fs::perm_options::replace, ec);
#endif
  }
  for (const auto& item : items) {
    if (skip.count(item)) continue;
    const fs::path dest = folder / P(item);
    fs::create_directories(dest.parent_path(), ec);
    fs::rename(tmp / P(item), dest, ec);
    if (ec) {
      message = "cannot move the plugin to " + U8(dest);
      cleanup();
      return false;
    }
  }
  cleanup();
  message = "installed in " + U8(folder);
  if (anyExtra) message += "; extra files in " + extrasDir;
  return true;
}

// ---------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------

Worker::Worker() : thread_([this] { Loop(); }) {}

Worker::~Worker() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  thread_.join();
}

void Worker::Run(std::function<Done()> task) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    tasks_.push_back(std::move(task));
  }
  cv_.notify_all();
}

void Worker::Loop() {
  for (;;) {
    std::function<Done()> task;
    {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [&] { return stop_ || !tasks_.empty(); });
      if (stop_) return;
      task = std::move(tasks_.front());
      tasks_.pop_front();
      ++running_;
    }
    Done done = task();
    std::lock_guard<std::mutex> lock(mu_);
    --running_;
    if (done) done_.push_back(std::move(done));
  }
}

void Worker::Poll() {
  std::vector<Done> batch;
  {
    std::lock_guard<std::mutex> lock(mu_);
    batch.swap(done_);
  }
  for (auto& d : batch) d();
}

bool Worker::Busy() const {
  std::lock_guard<std::mutex> lock(mu_);
  return running_ > 0 || !tasks_.empty();
}

}  // namespace reacollab::net
