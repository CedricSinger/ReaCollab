#include "core/history.h"

#include <algorithm>

#include "core/render.h"

namespace reacollab::history {

namespace {

// Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's algorithm).
int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = unsigned(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + int64_t(doe) - 719468;
}

std::set<std::string> Keys(const proto::Transaction& tx) {
  std::set<std::string> out;
  for (const auto& op : tx.ops) out.insert(op.object.Key());
  return out;
}

std::set<std::string> Keys(const Step& s) {
  std::set<std::string> out;
  for (const auto& o : s.objects) out.insert(o.object.Key());
  return out;
}

void Erase(std::vector<int>& v, int x) { v.erase(std::remove(v.begin(), v.end(), x), v.end()); }

}  // namespace

// YYYY-MM-DDTHH:MM:SS[.fraction](Z|+HH:MM|-HH:MM), as Go's time.RFC3339Nano writes it.
std::optional<double> ParseTime(const std::string& s) {
  auto digits = [&](size_t pos, size_t len, int& out) {
    if (pos + len > s.size()) return false;
    out = 0;
    for (size_t i = pos; i < pos + len; ++i) {
      if (s[i] < '0' || s[i] > '9') return false;
      out = out * 10 + (s[i] - '0');
    }
    return true;
  };
  auto at = [&](size_t pos, char c) { return pos < s.size() && (s[pos] == c || (c == 'T' && s[pos] == 't')); };
  int y, mo, d, h, mi, sec;
  if (!digits(0, 4, y) || !at(4, '-') || !digits(5, 2, mo) || !at(7, '-') || !digits(8, 2, d) || !at(10, 'T') ||
      !digits(11, 2, h) || !at(13, ':') || !digits(14, 2, mi) || !at(16, ':') || !digits(17, 2, sec))
    return std::nullopt;
  if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || sec > 60) return std::nullopt;
  size_t pos = 19;
  double frac = 0;
  if (at(pos, '.')) {
    double scale = 0.1;
    for (++pos; pos < s.size() && s[pos] >= '0' && s[pos] <= '9'; ++pos, scale /= 10) frac += (s[pos] - '0') * scale;
  }
  int offset = 0;
  if (pos + 1 == s.size() && (s[pos] == 'Z' || s[pos] == 'z')) {
    offset = 0;
  } else {
    int oh, om;
    if (pos + 6 != s.size() || (s[pos] != '+' && s[pos] != '-') || !digits(pos + 1, 2, oh) || !at(pos + 3, ':') ||
        !digits(pos + 4, 2, om))
      return std::nullopt;
    offset = (oh * 3600 + om * 60) * (s[pos] == '-' ? -1 : 1);
  }
  return double(DaysFromCivil(y, unsigned(mo), unsigned(d))) * 86400 + h * 3600 + mi * 60 + sec + frac - offset;
}

TxKind KindOf(const proto::Transaction& tx) {
  for (const auto& op : tx.ops) {
    if (op.kind == "undo") return TxKind::Undo;
    if (op.kind == "redo") return TxKind::Redo;
    if (op.kind == "restore") return TxKind::Restore;
  }
  return TxKind::Normal;
}

void Mirror::Clear() {
  txs_.clear();
  txIds_.clear();
  more_ = trimmed_ = false;
  dirty_ = true;
}

void Mirror::Add(const proto::Transaction& tx) {
  if (tx.ops.empty() || tx.ops.front().seq <= 0 || !txIds_.insert(tx.txId).second) return;
  txs_[tx.ops.front().seq] = tx;
  Trim();
  dirty_ = true;
}

// Pages are requested from the newest backwards, so a page says whether anything older
// than everything loaded exists (unless the mirror had to drop old transactions).
void Mirror::AddPage(const proto::HistoryPage& page) {
  for (const auto& tx : page.transactions) Add(tx);
  more_ = page.more || trimmed_;
}

void Mirror::Trim() {
  while (txs_.size() > opts_.maxTransactions) {
    txIds_.erase(txs_.begin()->second.txId);
    txs_.erase(txs_.begin());
    more_ = trimmed_ = true;
  }
}

int64_t Mirror::OldestSeq() const { return txs_.empty() ? 0 : txs_.begin()->first; }

int64_t Mirror::NewestSeq() const {
  if (txs_.empty()) return 0;
  return txs_.rbegin()->second.ops.back().seq;
}

const std::vector<Step>& Mirror::Steps() const {
  if (dirty_) Rebuild();
  return steps_;
}

const std::vector<Row>& Mirror::Rows() const {
  if (dirty_) Rebuild();
  return rows_;
}

const Step* Mirror::NextUndo(const std::string& user) const {
  if (dirty_) Rebuild();
  auto it = users_.find(user);
  if (it == users_.end() || it->second.done.empty()) return nullptr;
  return &steps_[size_t(it->second.done.back())];
}

const Step* Mirror::NextRedo(const std::string& user) const {
  if (dirty_) Rebuild();
  auto it = users_.find(user);
  if (it == users_.end() || it->second.redo.empty()) return nullptr;
  return &steps_[size_t(it->second.redo.back())];
}

std::optional<std::string> Mirror::LastAuthor(const proto::ObjectRef& o) const {
  if (dirty_) Rebuild();
  auto it = lastAuthor_.find(o.Key());
  if (it == lastAuthor_.end()) return std::nullopt;
  return it->second;
}

void Mirror::Rebuild() const {
  steps_.clear();
  rows_.clear();
  users_.clear();
  lastAuthor_.clear();
  std::map<std::string, int> opStep;   // op id -> step
  std::map<int, size_t> stepRow;       // step -> row

  for (const auto& [first, tx] : txs_) {
    // Rendered audio (§12.5) is no edit: not listed, not undoable, does not end a redo.
    if (!tx.ops.empty() && std::all_of(tx.ops.begin(), tx.ops.end(),
                                       [](const proto::Op& op) { return render::IsRender(op.object); }))
      continue;
    UserState& u = users_[tx.author];
    const TxKind kind = KindOf(tx);
    const int64_t last = tx.ops.back().seq;
    const double time = ParseTime(tx.ts).value_or(0);
    std::vector<proto::ObjectRef> objects;
    for (const auto& op : tx.ops) {
      lastAuthor_[op.object.Key()] = tx.author;
      objects.push_back(op.object);
    }

    if (kind == TxKind::Undo || kind == TxKind::Redo) {
      int s = -1;
      for (const auto& op : tx.ops)
        if (op.revertsOpId)
          if (auto it = opStep.find(*op.revertsOpId); it != opStep.end()) {
            s = it->second;
            break;
          }
      Row row{kind, tx.author, tx.label, tx.ts, first, last, objects, -1};
      if (s >= 0 && steps_[size_t(s)].author == tx.author) {
        Step& st = steps_[size_t(s)];
        row.label = st.label;
        row.step = s;
        for (const auto& op : tx.ops) {
          opStep[op.opId] = s;
          if (kind == TxKind::Undo)
            for (auto& so : st.objects)
              if (so.object == op.object) so.undoOpId = op.opId;
        }
        Erase(u.done, s);
        Erase(u.redo, s);
        if (kind == TxKind::Undo) {
          st.undone = true;
          u.redo.push_back(s);
        } else {
          st.undone = false;
          u.done.push_back(s);
        }
      }
      u.open = -1;
      rows_.push_back(std::move(row));
      continue;
    }

    // A new change: what was undone cannot be redone anymore.
    u.redo.clear();
    bool join = false;
    if (kind == TxKind::Normal && u.open >= 0) {
      const Step& st = steps_[size_t(u.open)];
      join = st.kind == TxKind::Normal && st.label == tx.label && Keys(st) == Keys(tx) &&
             time >= st.lastTime && time - st.lastTime <= opts_.groupWindow;
    }
    int s;
    if (join) {
      s = u.open;
      Step& st = steps_[size_t(s)];
      for (const auto& op : tx.ops)
        for (auto& so : st.objects)
          if (so.object == op.object) {
            so.after = op.afterHash;
            so.lastOpId = op.opId;
          }
      st.lastSeq = last;
      st.lastTime = time;
      rows_[stepRow[s]].lastSeq = last;
    } else {
      Step st;
      st.author = tx.author;
      st.label = tx.label;
      st.kind = kind;
      st.firstSeq = first;
      st.lastSeq = last;
      st.lastTime = time;
      for (const auto& op : tx.ops) st.objects.push_back({op.object, op.beforeHash, op.afterHash, op.opId, {}});
      s = int(steps_.size());
      steps_.push_back(std::move(st));
      u.done.push_back(s);
      stepRow[s] = rows_.size();
      rows_.push_back(Row{kind, tx.author, tx.label, tx.ts, first, last, objects, s});
    }
    for (const auto& op : tx.ops) opStep[op.opId] = s;
    u.open = kind == TxKind::Normal ? s : -1;
  }

  for (const auto& [user, u] : users_)
    for (int s : u.redo) steps_[size_t(s)].redoable = true;
  dirty_ = false;
}

}  // namespace reacollab::history
