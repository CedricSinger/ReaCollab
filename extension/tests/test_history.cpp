#include <cstdio>

#include "core/history.h"
#include "test.h"

using namespace reacollab;
using history::Mirror;
using history::TxKind;

namespace {

const proto::ObjectRef kA = proto::ObjectRef::Track("{A}");
const proto::ObjectRef kB = proto::ObjectRef::Track("{B}");

std::string H(char c) { return std::string(64, c); }

std::string Ts(double sec) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "2026-12-16T10:00:%06.3fZ", sec);
  return buf;
}

// Builds transactions with consecutive seqs.
struct Log {
  Mirror m;
  int64_t seq = 0;
  int n = 0;

  proto::Op Op(const std::string& kind, const proto::ObjectRef& o, std::optional<char> before,
               std::optional<char> after, std::optional<std::string> reverts = std::nullopt) {
    proto::Op op;
    op.opId = "op" + std::to_string(++n);
    op.kind = kind;
    op.object = o;
    if (before) op.beforeHash = H(*before);
    if (after) op.afterHash = H(*after);
    op.revertsOpId = reverts;
    return op;
  }

  proto::Transaction Tx(const std::string& author, double sec, const std::string& label, std::vector<proto::Op> ops) {
    proto::Transaction tx{"tx" + std::to_string(++n), author, Ts(sec), label, std::move(ops)};
    for (auto& op : tx.ops) op.seq = ++seq;
    m.Add(tx);
    return tx;
  }
};

}  // namespace

TEST_CASE("history: RFC 3339 times") {
  auto t = history::ParseTime("1970-01-01T00:00:00Z");
  CHECK(t && *t == 0);
  t = history::ParseTime("2026-12-16T10:00:01.5Z");
  auto u = history::ParseTime("2026-12-16T11:00:01.5+01:00");
  CHECK(t && u && *t == *u);
  CHECK(t && *t == 1797415201.5);
  CHECK(!history::ParseTime(""));
  CHECK(!history::ParseTime("2026-13-01T00:00:00Z"));
  CHECK(!history::ParseTime("2026-12-16T10:00:00"));
  CHECK(!history::ParseTime("2026-12-16T10:00:00Zx"));
  auto nano = history::ParseTime("2026-12-16T10:00:01.123456789Z");
  CHECK(nano && *nano > 1797415201.123 && *nano < 1797415201.124);
}

TEST_CASE("history: consecutive edits with the same label and objects form one step") {
  Log l;
  l.Tx("me", 0, "Volume", {l.Op("edit", kA, 'a', 'b')});
  l.Tx("me", 1, "Volume", {l.Op("edit", kA, 'b', 'c')});
  l.Tx("other", 1.5, "Pan", {l.Op("edit", kB, 'x', 'y')});  // others do not break a group
  l.Tx("me", 2, "Volume", {l.Op("edit", kA, 'c', 'd')});
  l.Tx("me", 10, "Volume", {l.Op("edit", kA, 'd', 'e')});  // too late
  l.Tx("me", 11, "Pan", {l.Op("edit", kA, 'e', 'f')});     // other label
  l.Tx("me", 12, "Pan", {l.Op("edit", kA, 'f', 'g'), l.Op("edit", kB, 'y', 'z')});  // other objects

  const auto& steps = l.m.Steps();
  CHECK(steps.size() == 5);
  CHECK(steps[0].objects.size() == 1);
  CHECK(steps[0].objects[0].before == H('a'));
  CHECK(steps[0].objects[0].after == H('d'));
  CHECK(steps[0].firstSeq == 1 && steps[0].lastSeq == 4);
  CHECK(l.m.Rows().size() == 5);
  CHECK(l.m.Rows()[0].lastSeq == 4);

  const history::Step* next = l.m.NextUndo("me");
  CHECK(next && next->label == "Pan" && next->objects.size() == 2);
  CHECK(l.m.NextUndo("other") && l.m.NextUndo("other")->objects[0].object == kB);
  CHECK(!l.m.NextRedo("me"));
  CHECK(l.m.LastAuthor(kB) == std::optional<std::string>("me"));
}

TEST_CASE("history: undo and redo move steps between the stacks") {
  Log l;
  auto t1 = l.Tx("me", 0, "One", {l.Op("edit", kA, 'a', 'b')});
  auto t2 = l.Tx("me", 5, "Two", {l.Op("edit", kA, 'b', 'c')});
  CHECK(l.m.NextUndo("me")->label == "Two");

  auto u2 = l.Tx("me", 6, "Undo: Two", {l.Op("undo", kA, 'c', 'b', t2.ops[0].opId)});
  CHECK(l.m.NextUndo("me")->label == "One");
  const history::Step* redo = l.m.NextRedo("me");
  CHECK(redo && redo->label == "Two" && redo->undone && redo->redoable);
  CHECK(redo && redo->objects[0].undoOpId == u2.ops[0].opId);
  CHECK(l.m.Rows().back().kind == TxKind::Undo && l.m.Rows().back().label == "Two");

  l.Tx("me", 7, "Undo: One", {l.Op("undo", kA, 'b', 'a', t1.ops[0].opId)});
  CHECK(!l.m.NextUndo("me"));
  CHECK(l.m.NextRedo("me")->label == "One");

  l.Tx("me", 8, "Redo: One", {l.Op("redo", kA, 'a', 'b', l.m.NextRedo("me")->objects[0].undoOpId)});
  CHECK(l.m.NextUndo("me")->label == "One");
  CHECK(l.m.NextRedo("me")->label == "Two");

  // An undo right after a redo is not grouped with anything; a new edit clears the redo stack.
  l.Tx("me", 9, "Three", {l.Op("edit", kA, 'b', 'd')});
  CHECK(!l.m.NextRedo("me"));
  CHECK(l.m.NextUndo("me")->label == "Three");
  CHECK(l.m.Steps()[1].undone && !l.m.Steps()[1].redoable);
}

TEST_CASE("history: an edit right after an undo is a new step") {
  Log l;
  auto t1 = l.Tx("me", 0, "Vol", {l.Op("edit", kA, 'a', 'b')});
  l.Tx("me", 0.5, "Undo: Vol", {l.Op("undo", kA, 'b', 'a', t1.ops[0].opId)});
  l.Tx("me", 1, "Vol", {l.Op("edit", kA, 'a', 'c')});
  CHECK(l.m.Steps().size() == 2);
  CHECK(l.m.NextUndo("me")->objects[0].before == H('a'));
  CHECK(l.m.NextUndo("me")->firstSeq == 3);
}

TEST_CASE("history: others' undos and undos of unknown steps do not touch my stacks") {
  Log l;
  auto mine = l.Tx("me", 0, "Mine", {l.Op("edit", kA, 'a', 'b')});
  l.Tx("other", 1, "Undo: ?", {l.Op("undo", kB, 'x', 'y', std::string("not-loaded"))});
  l.Tx("other", 2, "Undo: Mine", {l.Op("undo", kA, 'b', 'a', mine.ops[0].opId)});  // refused by the server anyway
  CHECK(l.m.NextUndo("me") && l.m.NextUndo("me")->label == "Mine");
  CHECK(!l.m.Steps()[0].undone);
  CHECK(l.m.Rows().size() == 3);
  CHECK(l.m.Rows()[1].step == -1);
}

TEST_CASE("history: pages, duplicates and the size limit") {
  Mirror m({3, 3});
  auto tx = [](int64_t seq) {
    proto::Op op;
    op.opId = "o" + std::to_string(seq);
    op.kind = "edit";
    op.object = kA;
    op.seq = seq;
    return proto::Transaction{"t" + std::to_string(seq), "me", Ts(double(seq)), "x" + std::to_string(seq), {op}};
  };
  m.Add(tx(5));
  m.Add(tx(5));
  CHECK(m.Size() == 1);
  m.AddPage({{tx(3), tx(4)}, true});
  CHECK(m.Size() == 3 && m.More() && m.OldestSeq() == 3 && m.NewestSeq() == 5);
  m.AddPage({{tx(2)}, false});  // would be 4: the oldest goes
  CHECK(m.Size() == 3 && m.OldestSeq() == 3 && m.More());
  m.Clear();
  m.AddPage({{tx(1)}, false});
  CHECK(!m.More());
  proto::Transaction empty{"e", "me", "", "", {}};
  m.Add(empty);
  CHECK(m.Size() == 1);
}

TEST_CASE("history: rendered audio is neither listed nor undoable") {
  Log l;
  l.Tx("me", 0, "Edit", {l.Op("edit", kA, 'a', 'b')});
  l.Tx("me", 1, "Rendered audio", {l.Op("create", proto::ObjectRef{"render", "{A}"}, std::nullopt, 'r')});
  CHECK(l.m.Rows().size() == 1);
  CHECK(l.m.Steps().size() == 1);
  CHECK(l.m.NextUndo("me") && l.m.NextUndo("me")->label == "Edit");
  // A render does not end the redo stack either.
  l.Tx("me", 2, "Undo", {l.Op("undo", kA, 'b', 'a', std::string("op1"))});
  l.Tx("other", 3, "Rendered audio", {l.Op("edit", proto::ObjectRef{"render", "{A}"}, 'r', 's')});
  l.Tx("me", 4, "Rendered audio", {l.Op("edit", proto::ObjectRef{"render", "{A}"}, 's', 't')});
  CHECK(l.m.NextRedo("me") && l.m.NextRedo("me")->label == "Edit");
}
