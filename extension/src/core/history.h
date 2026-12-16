#pragma once

// Shared history (ARCHITECTURE.md §9): a local mirror of the server's operation log and
// the undo/redo stacks derived from it. Independent of REAPER and of the network.
//
// The mirror holds committed transactions (without states), keyed by seq. Everything
// else is derived from them in seq order, so it is the same on every client and after a
// restart:
// - Undo steps: consecutive transactions of one user with the same label and the same
//   objects, less than `groupWindow` seconds apart, form one step (dragging a fader can
//   send several transactions).
// - Per user, a stack of done steps and a stack of undone ones. An undo transaction
//   (kind "undo", reverts_op_id naming an op of the step) moves its step to the undone
//   stack, a redo transaction moves it back. Any other transaction of that user clears
//   the undone stack (the steps cannot be redone anymore).

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/protocol.h"

namespace reacollab::history {

// Seconds since the epoch for an RFC 3339 time ("2026-12-15T18:00:00.123Z"); nullopt if
// it does not parse.
std::optional<double> ParseTime(const std::string& rfc3339);

enum class TxKind { Normal, Undo, Redo, Restore };

TxKind KindOf(const proto::Transaction& tx);

// One object within a step: its hash before the step and after it (nullopt: does not
// exist), and the op ids to name in reverts_op_id.
struct StepObject {
  proto::ObjectRef object;
  std::optional<std::string> before;
  std::optional<std::string> after;
  std::string lastOpId;  // last op of the step on this object (undo reverts it)
  std::string undoOpId;  // op of the latest undo of this step (redo reverts it)
};

struct Step {
  std::string author;
  std::string label;
  TxKind kind = TxKind::Normal;  // Normal or Restore
  int64_t firstSeq = 0;
  int64_t lastSeq = 0;
  double lastTime = 0;
  std::vector<StepObject> objects;  // in first-seen order
  bool undone = false;
  bool redoable = false;  // undone and still on the author's redo stack
};

// One line of the history window: a step, or an undo/redo of one.
struct Row {
  TxKind kind = TxKind::Normal;
  std::string author;
  std::string label;  // of the step (undo/redo rows: of the step they revert)
  std::string ts;     // of the first transaction
  int64_t firstSeq = 0;
  int64_t lastSeq = 0;
  std::vector<proto::ObjectRef> objects;
  int step = -1;  // index into Steps(); -1 if the reverted step is not loaded
};

class Mirror {
 public:
  struct Options {
    double groupWindow = 3;  // seconds
    size_t maxTransactions = 5000;
  };

  Mirror() = default;
  explicit Mirror(Options o) : opts_(o) {}

  void Clear();
  // A committed transaction (every op has its seq). Duplicates are ignored.
  void Add(const proto::Transaction& tx);
  // A page of older transactions (history.result).
  void AddPage(const proto::HistoryPage& page);

  bool Empty() const { return txs_.empty(); }
  size_t Size() const { return txs_.size(); }
  bool More() const { return more_; }  // older transactions exist on the server
  int64_t OldestSeq() const;          // 0 if empty
  int64_t NewestSeq() const;          // 0 if empty

  const std::vector<Step>& Steps() const;
  const std::vector<Row>& Rows() const;  // oldest first

  // The step `user` would undo / redo next, if any.
  const Step* NextUndo(const std::string& user) const;
  const Step* NextRedo(const std::string& user) const;

  // Author of the latest transaction that changed the object, if loaded.
  std::optional<std::string> LastAuthor(const proto::ObjectRef& o) const;

 private:
  struct UserState {
    std::vector<int> done;  // step indices, top = back
    std::vector<int> redo;
    int open = -1;  // step the next transaction may join
  };

  void Rebuild() const;
  void Trim();

  Options opts_;
  std::map<int64_t, proto::Transaction> txs_;  // by first seq
  std::set<std::string> txIds_;
  bool more_ = false;
  bool trimmed_ = false;  // dropped old transactions (maxTransactions)

  mutable bool dirty_ = true;
  mutable std::vector<Step> steps_;
  mutable std::vector<Row> rows_;
  mutable std::map<std::string, UserState> users_;
  mutable std::map<std::string, std::string> lastAuthor_;  // object key -> author
};

}  // namespace reacollab::history
