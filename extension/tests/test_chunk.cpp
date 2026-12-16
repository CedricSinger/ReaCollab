#include <fstream>
#include <map>
#include <sstream>

#include "core/chunk.h"
#include "core/protocol.h"
#include "core/project_state.h"
#include "core/sha256.h"
#include "test.h"

using namespace reacollab;

namespace {

std::string Fixture(const std::string& name) {
  std::ifstream f(std::string(REACOLLAB_FIXTURE_DIR) + "/" + name, std::ios::binary);
  CHECK(f.good());
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// Track GUIDs in the fixture project, by index.
const std::map<int, std::string> kOrder = {{0, "{7AC094A5-F31D-4331-9CDA-B2CD6E3EFBDD}"},
                                           {1, "{96D4D541-121C-4D69-A259-6727FCE4C31D}"},
                                           {2, "{1DA2604C-E4F1-4522-A336-27CFFB5AE7F5}"},
                                           {3, "{6B4962AE-AC8F-4D9F-AAEA-C55A1303E875}"}};
// After moving track 1 ("Synth") to the end.
const std::map<int, std::string> kReordered = {{0, "{7AC094A5-F31D-4331-9CDA-B2CD6E3EFBDD}"},
                                               {1, "{1DA2604C-E4F1-4522-A336-27CFFB5AE7F5}"},
                                               {2, "{6B4962AE-AC8F-4D9F-AAEA-C55A1303E875}"},
                                               {3, "{96D4D541-121C-4D69-A259-6727FCE4C31D}"}};

chunk::IndexToGuid IndexMap(const std::map<int, std::string>& m) {
  return [m](int i) -> std::optional<std::string> {
    auto it = m.find(i);
    if (it == m.end()) return std::nullopt;
    return it->second;
  };
}

chunk::GuidToIndex GuidMap(const std::map<int, std::string>& m) {
  return [m](const std::string& g) -> std::optional<int> {
    for (const auto& [i, guid] : m)
      if (guid == g) return i;
    return std::nullopt;
  };
}

std::string Norm(const std::string& fixture, chunk::Kind kind = chunk::Kind::Track,
                 const std::map<int, std::string>& order = kOrder) {
  return chunk::Normalize(Fixture(fixture), kind, IndexMap(order));
}

}  // namespace

TEST_CASE("sha256 test vectors") {
  CHECK(Sha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(Sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  CHECK(Sha256Hex(std::string(1000000, 'a')) ==
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // Lengths around the padding boundary.
  CHECK(Sha256Hex(std::string(55, 'x')) != Sha256Hex(std::string(56, 'x')));
  CHECK(Sha256Hex(std::string(64, 'x')).size() == 64);
}

TEST_CASE("chunk: UI-only actions normalize to the same state") {
  const std::string base = Norm("track_base.chunk");
  CHECK(Norm("track_item_selected.chunk") == base);

  // Opening the ReaEQ window changes ReaEQ's own state (a known noise source), so the
  // floating variants are compared with each other.
  const std::string closed = Norm("track_fx_closed.chunk");
  CHECK(Norm("track_fx_floating.chunk") == closed);
  CHECK(Norm("track_fxchain_open.chunk") == closed);
  CHECK(Norm("track_height.chunk") == closed);
  CHECK(Norm("track_armed.chunk") == closed);
  CHECK(Norm("track_envpoint_selected.chunk") == closed);

  CHECK(Norm("folder_collapsed.chunk") == Norm("folder_base.chunk"));
}

TEST_CASE("chunk: removed lines and kept content") {
  const std::string n = Norm("track_envpoint_selected.chunk");
  for (const char* gone : {"\nTRACKHEIGHT", "\nREC ", "\nISBUS", "\nBUSCOMP", "\nMIDIOUT", "\nSHOW ",
                           "\nLASTSEL", "\nDOCKED", "\nFLOATPOS", "\nLANEHEIGHT", "\nSEL "})
    CHECK(n.find(gone) == std::string::npos);
  for (const char* kept : {"<TRACK\n", "\nNAME Synth\n", "\nVOLPAN 0.5 0 -1 -1 1\n", "\nTRACKID {96D4D541",
                           "\n<VST \"VST: ReaEQ (Cockos)\"", "\nPT 0 0.14143807 0\n", "\nPT 0.5 0.3 0\n",
                           "\nIGUID {D35F2D92-BD6F-494F-BACB-ABC3C47796E9}\n", "\nE 3840 b0 7b 00\n"})
    CHECK(n.find(kept) != std::string::npos);
}

TEST_CASE("chunk: AUXRECV uses the source GUID, independent of track order") {
  const std::string before = Norm("send_receiver.chunk", chunk::Kind::Track, kOrder);
  const std::string after = Norm("send_receiver_reordered.chunk", chunk::Kind::Track, kReordered);
  CHECK(before == after);
  CHECK(before.find("\nAUXRECV {96D4D541-121C-4D69-A259-6727FCE4C31D} 0 1 ") != std::string::npos);

  // Applying it locally maps the GUID back to that project's index.
  const std::string local = chunk::Denormalize(before, chunk::Kind::Track, "", GuidMap(kReordered));
  CHECK(local.find("\nAUXRECV 3 0 1 ") != std::string::npos);
  // A send whose source track does not exist here is dropped.
  const std::string none = chunk::Denormalize(before, chunk::Kind::Track, "", GuidMap({}));
  CHECK(none.find("AUXRECV") == std::string::npos);
}

TEST_CASE("chunk: denormalize restores the local values of removed lines") {
  const std::string state = Norm("track_base.chunk");
  const std::string local = Fixture("track_armed.chunk");  // armed, custom height
  const std::string raw = chunk::Denormalize(state, chunk::Kind::Track, local, GuidMap(kOrder));
  CHECK(raw.rfind("<TRACK\n", 0) == 0);
  CHECK(raw.find("\nREC 1 1024 1 0 0 0 0 0\n") != std::string::npos);
  CHECK(raw.find("\nTRACKHEIGHT 120 0 0 0 0 0 0\n") != std::string::npos);
  CHECK(raw.find("\nISBUS 0 0\n") != std::string::npos);
  // Normalizing the result gives the state back.
  CHECK(chunk::Normalize(raw, chunk::Kind::Track, IndexMap(kOrder)) == state);
  // A new track (no local chunk) gets REAPER's defaults.
  const std::string fresh = chunk::Denormalize(state, chunk::Kind::Track, "", GuidMap(kOrder));
  CHECK(fresh.find("\nREC ") == std::string::npos);
}

TEST_CASE("chunk: master drops its machine-specific GUID") {
  const std::string m = Norm("master.chunk", chunk::Kind::Master);
  CHECK(m.find("TRACKID") == std::string::npos);
  CHECK(m.find("\nHWOUT") == std::string::npos);
  CHECK(m.find("\nVOLPAN 1 0 -1 -1 1\n") != std::string::npos);
  const std::string local = Fixture("master.chunk");
  const std::string raw = chunk::Denormalize(m, chunk::Kind::Master, local, {});
  CHECK(raw.find("\nTRACKID {5C170888-4F02-4FC7-8C61-1F3C03C59419}\n") != std::string::npos);
  CHECK(raw.find("\nHWOUT 0 0 1 0 0 0 0 -1:U -1\n") != std::string::npos);
}

TEST_CASE("chunk: item GUIDs") {
  const auto items = chunk::ItemGuids(Norm("track_base.chunk"));
  CHECK(items.size() == 1);
  CHECK(items.count("{D35F2D92-BD6F-494F-BACB-ABC3C47796E9}") == 1);
}

TEST_CASE("state formats round-trip") {
  using namespace reacollab::state;
  std::vector<TrackListEntry> tl = {{"{A}", 1}, {"{B}", 0}, {"{C}", -1}};
  CHECK(ParseTrackList(FormatTrackList(tl)) == tl);
  CHECK(!ParseTrackList("garbage"));

  TempoMap t;
  t.bpm = 98.5;
  t.markers = {{0, 98.5, 4, 4, false}, {12.25, 140, 0, 0, true}};
  CHECK(ParseTempo(FormatTempo(t)) == t);

  std::vector<Marker> m = {{false, 1.5, 0, 1, 0, "Verse 1"}, {true, 2, 6, 3, 16777471, ""}};
  auto parsed = ParseMarkers(FormatMarkers(m));
  CHECK(parsed && *parsed == m);
}

TEST_CASE("utf-8 validation") {
  using reacollab::proto::IsValidUtf8;
  CHECK(IsValidUtf8(""));
  CHECK(IsValidUtf8("plain ascii\n"));
  CHECK(IsValidUtf8("Gr\xc3\xbc\xc3\x9f" "e \xe2\x82\xac \xf0\x9f\x8e\xb8"));  // Grüße € 🎸
  CHECK(!IsValidUtf8("Gr\xfc\xdf" "e"));        // Latin-1
  CHECK(!IsValidUtf8("\xc3"));               // truncated
  CHECK(!IsValidUtf8("\xe2\x82"));           // truncated
  CHECK(!IsValidUtf8("\xc0\xaf"));           // overlong
  CHECK(!IsValidUtf8("\xed\xa0\x80"));       // surrogate
  CHECK(!IsValidUtf8("\xf4\x90\x80\x80"));   // above U+10FFFF
}

// ---------------------------------------------------------------------------
// Media (M5)
// ---------------------------------------------------------------------------

#include "core/media.h"

namespace {

const std::string kH1(64, 'a');
const std::string kH2(64, 'b');

}  // namespace

TEST_CASE("sha256: incremental equals one-shot") {
  std::string data;
  for (int i = 0; i < 1000; ++i) data += char(i * 7);
  for (size_t piece : {1u, 3u, 63u, 64u, 65u, 200u}) {
    reacollab::Sha256 h;
    for (size_t i = 0; i < data.size(); i += piece) h.Update(std::string_view(data).substr(i, piece));
    CHECK(h.FinalHex() == reacollab::Sha256Hex(data));
  }
  reacollab::Sha256 empty;
  CHECK(empty.FinalHex() == reacollab::Sha256Hex(""));
}

TEST_CASE("media: references and names") {
  using namespace reacollab::media;
  const Ref r{kH1, "guitar take.wav"};
  CHECK(FormatRef(r) == "media/" + kH1 + "/guitar take.wav");
  CHECK(ParseRef(FormatRef(r)) == r);
  CHECK(!ParseRef("media/" + kH1 + "/"));
  CHECK(!ParseRef("media/" + kH1 + "/a/b.wav"));
  CHECK(!ParseRef("media/" + std::string(64, 'G') + "/a.wav"));
  CHECK(!ParseRef("/Users/me/a.wav"));
  CHECK(BaseName("C:\\Audio\\a.wav") == "a.wav");
  CHECK(BaseName("/x/y/b.wav") == "b.wav");
  CHECK(BaseName("c.wav") == "c.wav");
  CHECK(SafeName("a:b?.wav") == "a_b_.wav");
  CHECK(SafeName("con.wav") == "_con.wav");
  CHECK(SafeName("name. ") == "name");
  CHECK(SafeName("..") == "_");
  CHECK(SafeName("Mein Song") == "Mein Song");
  CHECK((RefFromDownloadPath("/Users/me/ReaCollab/demo/media/" + kH1 + "/a.wav") == Ref{kH1, "a.wav"}));
  CHECK((RefFromDownloadPath("C:\\RC\\demo\\media\\" + kH1 + "\\a.wav") == Ref{kH1, "a.wav"}));
  CHECK(!RefFromDownloadPath("/Users/me/other/" + kH1 + "/a.wav"));
  CHECK(!RefFromDownloadPath("/Users/me/media/a.wav"));
}

TEST_CASE("chunk: media paths become references and back") {
  const std::string raw = Fixture("track_audio.chunk");
  CHECK((chunk::MediaPaths(raw) == std::set<std::string>{"/Users/me/Music/Song/Audio/guitar.wav",
                                                         "C:\\Users\\me\\Audio\\take \"1\".wav",
                                                         "/Volumes/gone/missing.wav"}));
  using reacollab::media::Ref;
  const chunk::PathToRef toRef = [](const std::string& p) -> std::optional<Ref> {
    if (p == "/Users/me/Music/Song/Audio/guitar.wav") return Ref{kH1, "guitar.wav"};
    if (p == "C:\\Users\\me\\Audio\\take \"1\".wav") return Ref{kH2, "take \"1\".wav"};
    return std::nullopt;  // missing file: path stays
  };
  const std::string state = chunk::Normalize(raw, chunk::Kind::Track, {}, toRef);
  CHECK(state.find("FILE \"media/" + kH1 + "/guitar.wav\"\n") != std::string::npos);
  CHECK(state.find("FILE 'media/" + kH2 + "/take \"1\".wav' 1\n") != std::string::npos);  // rest kept
  CHECK(state.find("FILE \"/Volumes/gone/missing.wav\"\n") != std::string::npos);
  CHECK(state.find("/Users/me/Music") == std::string::npos);
  const auto refs = chunk::MediaRefs(state);
  CHECK(refs.size() == 2);
  CHECK(refs.count(kH1) && refs.at(kH1) == "guitar.wav");
  CHECK(refs.count(kH2) && refs.at(kH2) == "take \"1\".wav");
  // Without a mapping nothing changes (and the item name "take "1".wav" is no FILE line).
  CHECK(chunk::Normalize(raw, chunk::Kind::Track, {}) == chunk::Normalize(raw, chunk::Kind::Track, {}, {}));
  CHECK(chunk::MediaRefs(chunk::Normalize(raw, chunk::Kind::Track, {})).empty());

  const chunk::RefToPath toPath = [](const Ref& r) -> std::optional<std::string> {
    return "/collab/demo/media/" + r.hash + "/" + r.fileName;
  };
  const std::string local = chunk::Denormalize(state, chunk::Kind::Track, "", {}, toPath);
  CHECK(local.find("FILE \"/collab/demo/media/" + kH1 + "/guitar.wav\"\n") != std::string::npos);
  CHECK(local.find("FILE '/collab/demo/media/" + kH2 + "/take \"1\".wav' 1\n") != std::string::npos);
  CHECK(local.find("FILE \"/Volumes/gone/missing.wav\"\n") != std::string::npos);
  // Reading the applied chunk back gives the same state again (downloaded copies are recognized).
  const chunk::PathToRef fromDownload = [](const std::string& p) { return reacollab::media::RefFromDownloadPath(p); };
  CHECK(chunk::Normalize(local, chunk::Kind::Track, {}, fromDownload) == state);
}

TEST_CASE("chunk: plugin file registrations travel as RCFXFILES, not in the EXT block") {
  const std::string raw =
      "<TRACK\nNAME A\n<EXT\nreacollab_fxfiles v1;x\nother_ext 1\n>\n<FXCHAIN\nSHOW 0\n>\n>\n";
  const std::string norm = chunk::Normalize(raw, chunk::Kind::Track, {});
  CHECK(norm.find("reacollab_fxfiles") == std::string::npos);
  CHECK(norm.find("other_ext 1") != std::string::npos);
  const std::string withLine = norm.substr(0, norm.size() - 2) + "RCFXFILES v1;abc\n>\n";
  const std::string back = chunk::Denormalize(withLine, chunk::Kind::Track, raw, {});
  CHECK(back.find("RCFXFILES") == std::string::npos);
  CHECK(back.find("NAME A") != std::string::npos);
}
