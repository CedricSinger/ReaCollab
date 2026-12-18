// Plugin packages on disk: zip round trips, packing, installing (ARCHITECTURE.md §12.3).

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <thread>
#include <sstream>

#include "net/plugin_files.h"
#include "net/zip.h"
#include "test.h"

using namespace reacollab;
namespace fs = std::filesystem;

namespace {

struct TempDir {
  fs::path path;
  TempDir() {
    std::random_device rd;
    path = fs::temp_directory_path() / ("reacollab-files-test-" + std::to_string(rd()) + std::to_string(rd()));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  std::string operator/(const std::string& rel) const { return (path / rel).string(); }
};

void WriteFile(const fs::path& p, const std::string& content) {
  fs::create_directories(p.parent_path());
  std::ofstream f(p, std::ios::binary);
  f << content;
}

std::string ReadFile(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::ostringstream s;
  s << f.rdbuf();
  return s.str();
}

std::string Noise(size_t n) {
  std::mt19937 g(7);
  std::string s(n, '\0');
  for (auto& c : s) c = char(g() & 0xFF);
  return s;
}

// A fake VST3 bundle with a moduleinfo.json, an executable and (not on Windows) a symlink.
fs::path MakeBundle(const fs::path& dir) {
  const fs::path b = dir / "Thing.vst3";
  WriteFile(b / "Contents" / "Resources" / "moduleinfo.json", "{\n  \"Name\": \"Thing\",\n  \"Version\": \"1.4.2\"\n}");
  WriteFile(b / "Contents" / "MacOS" / "Thing", Noise(300000));
  WriteFile(b / "Contents" / "Info.plist",
            "<plist><dict><key>CFBundleShortVersionString</key><string>1.4.0</string></dict></plist>");
#ifndef _WIN32
  fs::permissions(b / "Contents" / "MacOS" / "Thing", fs::perms(0755), fs::perm_options::replace);
  fs::create_symlink("MacOS/Thing", b / "Contents" / "Current");
#endif
  return b;
}

proto::PluginEntry Vst3Entry() {
  proto::PluginEntry e;
  e.format = "VST3";
  e.name = "Thing (Someone)";
  e.file = "Thing.vst3";
  e.version = "1.4.2";
  return e;
}

}  // namespace

TEST_CASE("zip: entries round trip with deflate, folders and modes") {
  TempDir t;
  const std::string text(5000, 'a');
  const std::string bin = Noise(70000);
  {
    net::zip::Writer w;
    CHECK(w.Open(t / "a.zip"));
    CHECK(w.AddData("x/text.txt", text));
    CHECK(w.AddData("x/bin", bin, 0755));
    CHECK(w.AddDir("x/empty/"));
    CHECK(w.AddSymlink("x/link", "bin"));
    CHECK(w.AddData("ü-名前.txt", "utf8"));
    CHECK(w.AddData("empty.txt", ""));
    CHECK(w.Close());
  }
  net::zip::Reader r;
  CHECK(r.Open(t / "a.zip"));
  CHECK(r.Entries().size() == 6);
  std::string out;
  for (const auto& e : r.Entries()) {
    if (e.name == "x/text.txt") {
      CHECK(r.ReadData(e, out) && out == text);
      CHECK(e.csize < e.usize);
    } else if (e.name == "x/bin") {
      CHECK(r.ExtractFile(e, t / "bin.out") && ReadFile(t / "bin.out") == bin);
      CHECK((e.mode & 0777) == 0755);
    } else if (e.name == "x/empty/") {
      CHECK(e.IsDir());
    } else if (e.name == "x/link") {
      CHECK(e.IsSymlink() && r.ReadData(e, out) && out == "bin");
    } else if (e.name == "ü-名前.txt") {
      CHECK(r.ReadData(e, out) && out == "utf8");
    } else if (e.name == "empty.txt") {
      CHECK(r.ReadData(e, out) && out.empty());
    } else {
      CHECK(false);
    }
  }
}

TEST_CASE("zip: the system unzip reads our archives") {
#ifndef _WIN32
  TempDir t;
  {
    net::zip::Writer w;
    CHECK(w.Open(t / "a.zip"));
    CHECK(w.AddData("dir/hello.txt", std::string(1000, 'h')));
    CHECK(w.Close());
  }
  if (std::system("command -v unzip >/dev/null 2>&1") == 0) {
    const std::string cmd = "unzip -tq '" + (t / "a.zip") + "' >/dev/null 2>&1";
    CHECK(std::system(cmd.c_str()) == 0);
  }
#endif
}

TEST_CASE("zip: damaged archives and content are refused") {
  TempDir t;
  WriteFile(t / "junk.zip", "not a zip at all");
  net::zip::Reader r;
  CHECK(!r.Open(t / "junk.zip"));
  {
    net::zip::Writer w;
    CHECK(w.Open(t / "a.zip"));
    CHECK(w.AddData("f", Noise(10000)));
    CHECK(w.Close());
  }
  std::string data = ReadFile(t / "a.zip");
  data[60] = char(data[60] ^ 0x55);  // inside the deflated content
  WriteFile(t / "b.zip", data);
  net::zip::Reader r2;
  if (r2.Open(t / "b.zip")) {
    std::string out;
    CHECK(!r2.ReadData(r2.Entries()[0], out));
  }
}

TEST_CASE("zip: safe entry names") {
  using net::zip::SafeEntryName;
  CHECK(SafeEntryName("plugin/Thing.vst3/Contents/x"));
  CHECK(SafeEntryName("a/"));
  CHECK(!SafeEntryName(""));
  CHECK(!SafeEntryName("/abs"));
  CHECK(!SafeEntryName("../up"));
  CHECK(!SafeEntryName("a/../../b"));
  CHECK(!SafeEntryName("a/./b"));
  CHECK(!SafeEntryName("a\\b"));
  CHECK(!SafeEntryName("C:/x"));
  CHECK(!SafeEntryName(std::string("a\x01")));
}

TEST_CASE("plugin files: version, index and resolve") {
  TempDir t;
  const fs::path bundle = MakeBundle(t.path / "VST3");
  CHECK(net::ReadPluginVersion(bundle.string()) == "1.4.2");
  fs::remove(bundle / "Contents" / "Resources" / "moduleinfo.json");
  CHECK(net::ReadPluginVersion(bundle.string()) == "1.4.0");
  CHECK(net::ReadPluginVersion((t / "missing")).empty());

  WriteFile(t.path / "VST" / "sub" / "Old.dll", "x");
  const auto index = net::IndexPluginFolders({(t.path / "VST3").string(), (t.path / "VST").string(), ""});
  CHECK(index.count("thing.vst3") == 1);
  CHECK(index.count("old.dll") == 1);
  CHECK(index.size() == 2);  // nothing inside the bundle

  CHECK(net::ResolvePluginPath(Vst3Entry(), index, "") == bundle.string());
  proto::PluginEntry vst2;
  vst2.format = "VST";
  vst2.file = "OLD.DLL";
  CHECK(!net::ResolvePluginPath(vst2, index, "").empty());
  vst2.file = "none.dll";
  CHECK(net::ResolvePluginPath(vst2, index, "").empty());

  WriteFile(t.path / "Effects" / "Saike" / "comp.jsfx", "desc: comp\nimport lib/util.jsfx-inc\n  import  shared.jsfx-inc  \n");
  WriteFile(t.path / "Effects" / "Saike" / "lib" / "util.jsfx-inc", "import ../../common.jsfx-inc\n");
  WriteFile(t.path / "Effects" / "shared.jsfx-inc", "// shared\n");
  WriteFile(t.path / "Effects" / "common.jsfx-inc", "import shared.jsfx-inc\n");
  proto::PluginEntry js;
  js.format = "JS";
  js.ident = "Saike/comp";
  const std::string jsPath = net::ResolvePluginPath(js, index, (t.path / "Effects").string());
  CHECK(!jsPath.empty());
  const auto items = net::PluginItems(js, jsPath, (t.path / "Effects").string());
  std::set<std::string> names;
  for (const auto& i : items) names.insert(i.name);
  const std::set<std::string> want{"Saike/comp.jsfx", "Saike/lib/util.jsfx-inc", "shared.jsfx-inc", "common.jsfx-inc"};
  CHECK(names == want);
}

TEST_CASE("plugin files: pack and install a bundle with extras") {
  TempDir t;
  const fs::path bundle = MakeBundle(t.path / "src");
  WriteFile(t.path / "src" / "presets" / "a.fxp", "preset");
  PackJob job;
  job.plugin = Vst3Entry();
  job.items = net::PluginItems(job.plugin, bundle.string(), "");
  job.extras = {(t.path / "src" / "presets").string()};
  std::string error;
  const auto packed = net::PackPlugin(job, t / "work", "job 1", error);
  CHECK(packed.has_value());
  if (!packed) return;
  CHECK(packed->hash.size() == 64 && packed->size == fs::file_size(packed->path));
  CHECK(!fs::exists(t.path / "work" / "job 1.zip.part"));

  proto::PluginPackage p;
  p.format = "VST3";
  p.name = job.plugin.name;
  net::InstallTargets targets;
  targets.folders["VST3"] = t / "dest/VST3";
  targets.extrasFolder = t / "dest/extras";
  std::string message;
  CHECK(net::InstallPackage(packed->path, p, targets, message));
  const fs::path installed = t.path / "dest" / "VST3" / "Thing.vst3";
  CHECK(ReadFile(installed / "Contents" / "MacOS" / "Thing") == ReadFile(bundle / "Contents" / "MacOS" / "Thing"));
  CHECK(fs::exists(t.path / "dest" / "extras" / "Thing (Someone)" / "presets" / "a.fxp"));
#ifndef _WIN32
  CHECK((fs::status(installed / "Contents" / "MacOS" / "Thing").permissions() & fs::perms::owner_exec) != fs::perms::none);
  CHECK(fs::is_symlink(installed / "Contents" / "Current"));
  CHECK(fs::read_symlink(installed / "Contents" / "Current") == "MacOS/Thing");
#endif
  // No leftovers from the temporary install folder.
  for (const auto& e : fs::directory_iterator(t.path / "dest" / "VST3"))
    CHECK(e.path().filename() == "Thing.vst3");

  // A second install would replace the plugin: refused.
  CHECK(!net::InstallPackage(packed->path, p, targets, message));
  CHECK(message.find("already exists") != std::string::npos);
}

TEST_CASE("plugin files: install refuses what does not match") {
  TempDir t;
  const fs::path bundle = MakeBundle(t.path / "src");
  PackJob job;
  job.plugin = Vst3Entry();
  job.items = net::PluginItems(job.plugin, bundle.string(), "");
  std::string error, message;
  const auto packed = net::PackPlugin(job, t / "work", "j", error);
  CHECK(packed.has_value());
  if (!packed) return;
  proto::PluginPackage p;
  p.format = "VST3";
  net::InstallTargets targets;
  CHECK(!net::InstallPackage(packed->path, p, targets, message));  // no folder for VST3
  p.format = "CLAP";
  targets.folders["CLAP"] = t / "clap";
  CHECK(!net::InstallPackage(packed->path, p, targets, message));  // offer says CLAP
  p.format = "VST3";
  targets.folders["VST3"] = t / "vst3";
  targets.maxUnpacked = 1000;
  CHECK(!net::InstallPackage(packed->path, p, targets, message));
  CHECK(message.find("size limit") != std::string::npos);

  // Hand-made packages with unsafe content.
  auto bad = [&](auto add) {
    net::zip::Writer w;
    w.Open(t / "bad.zip");
    w.AddData(net::kPackageInfo, R"({"format":"VST3","items":["x"]})");
    add(w);
    w.Close();
    targets.maxUnpacked = 0;
    return !net::InstallPackage(t / "bad.zip", p, targets, message);
  };
  CHECK(bad([](net::zip::Writer& w) { w.AddData("plugin/../../evil", "x"); }));
  CHECK(bad([](net::zip::Writer& w) { w.AddData("other/x", "x"); }));
#ifndef _WIN32
  CHECK(bad([](net::zip::Writer& w) { w.AddSymlink("plugin/x/link", "../../../etc/passwd"); }));
  CHECK(bad([](net::zip::Writer& w) { w.AddSymlink("plugin/x/link", "/etc/passwd"); }));
#endif
  CHECK(!fs::exists(t.path / "evil"));
  WriteFile(t.path / "nopkg.zip", "");
  CHECK(!net::InstallPackage(t / "nopkg.zip", p, targets, message));
}

TEST_CASE("plugin files: JSFX install keeps identical files, refuses different ones") {
  TempDir t;
  const fs::path effects = t.path / "Effects";
  WriteFile(effects / "Saike" / "comp.jsfx", "desc: comp\nimport shared.jsfx-inc\n");
  WriteFile(effects / "shared.jsfx-inc", "// shared\n");
  proto::PluginEntry js;
  js.format = "JS";
  js.name = "Comp";
  js.ident = "Saike/comp";
  PackJob job;
  job.plugin = js;
  job.items = net::PluginItems(js, net::ResolvePluginPath(js, {}, effects.string()), effects.string());
  CHECK(job.items.size() == 2);
  std::string error, message;
  const auto packed = net::PackPlugin(job, t / "work", "j", error);
  CHECK(packed.has_value());
  if (!packed) return;
  proto::PluginPackage p;
  p.format = "JS";
  net::InstallTargets targets;
  const fs::path other = t.path / "Other" / "Effects";
  targets.folders["JS"] = other.string();
  WriteFile(other / "shared.jsfx-inc", "// shared\n");  // already there, identical
  CHECK(net::InstallPackage(packed->path, p, targets, message));
  CHECK(ReadFile(other / "Saike" / "comp.jsfx") == "desc: comp\nimport shared.jsfx-inc\n");

  fs::remove(other / "Saike" / "comp.jsfx");
  WriteFile(other / "shared.jsfx-inc", "// changed\n");
  CHECK(!net::InstallPackage(packed->path, p, targets, message));
  CHECK(ReadFile(other / "shared.jsfx-inc") == "// changed\n");
  CHECK(!fs::exists(other / "Saike" / "comp.jsfx"));
}

TEST_CASE("plugin files: JSFX found in the Effects folder") {
  TempDir t;
  const fs::path fx = t.path / "Effects";
  WriteFile(fx / "Saike" / "comp.jsfx", "// a comment\r\ndesc:  Saike Comp  \r\nslider1:0<0,1>x\r\n");
  WriteFile(fx / "utility" / "volume", "\xEF\xBB\xBF" "desc:Volume\n@sample\n");
  WriteFile(fx / "Saike" / "lib.jsfx-inc", "desc:not an effect\n");
  WriteFile(fx / "Saike" / "readme.txt", "just text\n");
  WriteFile(fx / ".git" / "x.jsfx", "desc:hidden\n");
  auto found = net::FindJsEffects(fx.string());
  std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.ident < b.ident; });
  CHECK(found.size() == 2);
  if (found.size() != 2) return;
  CHECK(found[0].ident == "Saike/comp.jsfx");
  CHECK(found[0].name == "Saike Comp");
  CHECK(found[0].format == "JS");
  CHECK(found[1].ident == "utility/volume");
  CHECK(found[1].name == "Volume");
  CHECK(net::FindJsEffects((t.path / "missing").string()).empty());
}

TEST_CASE("plugin files: packing stops at the size limit") {
  TempDir t;
  const fs::path bundle = MakeBundle(t.path / "src");
  PackJob job;
  job.plugin = Vst3Entry();
  job.items = net::PluginItems(job.plugin, bundle.string(), "");
  job.maxSize = 1000;
  std::string error;
  CHECK(!net::PackPlugin(job, t / "work", "j", error).has_value());
  CHECK(!error.empty());
  CHECK(!fs::exists(t.path / "work" / "j.zip.part"));
  CHECK(!fs::exists(t.path / "work" / "j.zip"));
}

TEST_CASE("worker: tasks run in order, results come back on Poll") {
  std::vector<int> order;
  std::atomic<int> ran{0};
  {
    net::Worker w;
    for (int i = 0; i < 5; ++i)
      w.Run([&, i]() -> net::Worker::Done {
        ++ran;
        return [&, i] { order.push_back(i); };
      });
    for (int n = 0; n < 500 && (w.Busy() || ran < 5); ++n) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK(order.empty());
    w.Poll();
  }
  CHECK((order == std::vector<int>{0, 1, 2, 3, 4}));
}
