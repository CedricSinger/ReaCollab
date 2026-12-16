#include "net/media_library.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

#include <ixwebsocket/IXHttpClient.h>

#include "core/sha256.h"
#include "net/fs_util.h"

namespace reacollab::net {

namespace fs = std::filesystem;

namespace {

constexpr double kMaxBackoff = 60;

double Now() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct FileInfo {
  uint64_t size = 0;
  int64_t mtime = 0;
};

std::optional<FileInfo> Stat(const std::string& path) {
  std::error_code ec;
  const fs::path p = P(path);
  if (!fs::is_regular_file(p, ec) || ec) return std::nullopt;
  const auto size = fs::file_size(p, ec);
  if (ec) return std::nullopt;
  const auto t = fs::last_write_time(p, ec);
  if (ec) return std::nullopt;
  return FileInfo{size, static_cast<int64_t>(t.time_since_epoch().count())};
}

// Hashes a file; nullopt if it cannot be read (or we are shutting down).
std::optional<std::string> HashFile(const std::string& path, const std::atomic<bool>& stop) {
  std::ifstream f(P(path), std::ios::binary);
  if (!f) return std::nullopt;
  Sha256 h;
  std::vector<char> buf(1 << 20);
  while (f) {
    if (stop) return std::nullopt;
    f.read(buf.data(), std::streamsize(buf.size()));
    if (f.gcount() > 0) h.Update(buf.data(), size_t(f.gcount()));
  }
  if (f.bad()) return std::nullopt;
  return h.FinalHex();
}

std::optional<uint64_t> HeaderNumber(const ix::HttpResponsePtr& r, const char* name) {
  auto it = r->headers.find(name);
  if (it == r->headers.end()) return std::nullopt;
  try {
    return std::stoull(it->second);
  } catch (...) {
    return std::nullopt;
  }
}

bool Ok(const ix::HttpResponsePtr& r) { return r && r->errorCode == ix::HttpErrorCode::Ok; }

}  // namespace

MediaLibrary::MediaLibrary() {
  hasher_ = std::thread([this] { HashLoop(); });
  transfer_ = std::thread([this] { TransferLoop(); });
}

MediaLibrary::~MediaLibrary() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = true;
    if (cancelRunning_) *cancelRunning_ = true;
  }
  hashCv_.notify_all();
  transferCv_.notify_all();
  hasher_.join();
  transfer_.join();
}

// ---------------------------------------------------------------------------
// Configuration and the hash cache
// ---------------------------------------------------------------------------

void MediaLibrary::SetRoot(const std::string& root) {
  if (root == root_) return;
  root_ = root;
  std::error_code ec;
  fs::create_directories(P(root), ec);
  std::lock_guard<std::mutex> lock(mu_);
  cacheFile_ = root.empty() ? std::string() : U8(P(root) / "hash-cache.tsv");
  packageDir_ = root.empty() ? std::string() : U8(P(root) / "packages");
  LoadCache();
}

void MediaLibrary::LoadCache() {
  if (cacheFile_.empty()) return;
  std::ifstream f(P(cacheFile_), std::ios::binary);
  std::string line;
  while (std::getline(f, line)) {
    // hash \t size \t mtime \t path
    std::istringstream in(line);
    std::string hash, size, mtime, path;
    if (!std::getline(in, hash, '\t') || !std::getline(in, size, '\t') || !std::getline(in, mtime, '\t') ||
        !std::getline(in, path) || !media::IsHash(hash))
      continue;
    try {
      Entry e{std::stoull(size), std::stoll(mtime), hash};
      byPath_[path] = e;
      byHash_[hash] = path;
    } catch (...) {
    }
  }
}

void MediaLibrary::AddEntryLocked(const std::string& path, const Entry& e) {
  byPath_[path] = e;
  if (e.hash.empty()) return;
  byHash_[e.hash] = path;
  if (cacheFile_.empty() || path.find_first_of("\t\r\n") != std::string::npos) return;
  std::ofstream f(P(cacheFile_), std::ios::binary | std::ios::app);
  f << e.hash << '\t' << e.size << '\t' << e.mtime << '\t' << path << '\n';
}

void MediaLibrary::SetPluginDataRoot(const std::string& folder) {
  std::lock_guard<std::mutex> lock(mu_);
  pluginDataRoot_ = folder;
}

std::string MediaLibrary::PackageFolder() const {
  std::lock_guard<std::mutex> lock(mu_);
  return packageDir_;
}

void MediaLibrary::Configure(const std::string& httpBase, const std::string& token, const std::string& session) {
  std::lock_guard<std::mutex> lock(mu_);
  httpBase_ = httpBase;
  token_ = token;
  const std::string dir = root_.empty() ? std::string() : U8(P(root_) / media::SafeName(session));
  if (dir != sessionDir_) {
    sessionDir_ = dir;
    ++generation_;
    jobs_.clear();
    queuedUploads_.clear();
    queuedDownloads_.clear();
    if (cancelRunning_) *cancelRunning_ = true;
  }
  transferCv_.notify_all();
}

// ---------------------------------------------------------------------------
// Paths <-> references (main thread)
// ---------------------------------------------------------------------------

std::optional<media::Ref> MediaLibrary::RefForPath(const std::string& path, bool& pending) {
  pending = false;
  if (auto r = media::RefFromDownloadPath(path)) return r;  // also while still downloading
  const auto st = Stat(path);
  std::lock_guard<std::mutex> lock(mu_);
  if (!st) {
    // Missing. If we knew its content, the others still have it: keep the reference, so
    // a deleted or moved file here does not take their copy offline. Otherwise the path stays.
    auto it = byPath_.find(path);
    if (it == byPath_.end() || it->second.hash.empty()) return std::nullopt;
    return media::Ref{it->second.hash, media::BaseName(path)};
  }
  if (auto it = byPath_.find(path); it != byPath_.end() && it->second.size == st->size && it->second.mtime == st->mtime) {
    if (it->second.hash.empty()) return std::nullopt;  // unreadable
    return media::Ref{it->second.hash, media::BaseName(path)};
  }
  pending = true;
  if (!hashingAllowed_) return std::nullopt;
  if (hashPending_.insert(path).second) {
    hashQueue_.push_back(path);
    hashCv_.notify_one();
  }
  return std::nullopt;
}

bool MediaLibrary::HasLocalLocked(const std::string& hash) const {
  auto h = byHash_.find(hash);
  if (h == byHash_.end()) return false;
  auto e = byPath_.find(h->second);
  if (e == byPath_.end() || e->second.hash != hash) return false;
  const auto st = Stat(h->second);
  return st && st->size == e->second.size && st->mtime == e->second.mtime;
}

std::string MediaLibrary::DownloadPathLocked(const media::Ref& ref) const {
  const fs::path dir = sessionDir_.empty() ? P(root_) : P(sessionDir_);
  return U8(dir / "media" / ref.hash / P(media::SafeName(ref.fileName)));
}

std::string MediaLibrary::LocalPath(const media::Ref& ref) {
  std::lock_guard<std::mutex> lock(mu_);
  if (HasLocalLocked(ref.hash)) return byHash_.at(ref.hash);
  return DownloadPathLocked(ref);
}

std::string MediaLibrary::PluginDataPath(const media::Ref& ref) {
  std::lock_guard<std::mutex> lock(mu_);
  if (HasLocalLocked(ref.hash)) return byHash_.at(ref.hash);
  return DestLocked(MakeJob(false, ref.hash, ref.fileName, Kind::PluginFile));
}

std::string MediaLibrary::DestLocked(const Job& job) const {
  if (job.kind == Kind::Package) return U8(P(packageDir_) / P(job.hash + ".zip"));
  if (job.kind == Kind::PluginFile && !pluginDataRoot_.empty())
    return U8(P(pluginDataRoot_) / job.hash / P(media::SafeName(job.fileName)));
  return DownloadPathLocked({job.hash, job.fileName});
}

bool MediaLibrary::HasLocal(const std::string& hash) {
  std::lock_guard<std::mutex> lock(mu_);
  return HasLocalLocked(hash);
}

// ---------------------------------------------------------------------------
// Hashing thread
// ---------------------------------------------------------------------------

void MediaLibrary::HashLoop() {
  for (;;) {
    std::string path;
    {
      std::unique_lock<std::mutex> lock(mu_);
      hashCv_.wait(lock, [&] { return stop_ || !hashQueue_.empty(); });
      if (stop_) return;
      path = hashQueue_.front();
    }
    const auto before = Stat(path);
    const auto hash = before ? HashFile(path, stop_) : std::nullopt;
    const auto after = Stat(path);
    if (stop_) return;
    std::lock_guard<std::mutex> lock(mu_);
    hashQueue_.pop_front();
    hashPending_.erase(path);
    // Changed while it was hashed (e.g. still being written): hashed again when asked again.
    if (before && after && before->size == after->size && before->mtime == after->mtime)
      AddEntryLocked(path, Entry{before->size, before->mtime, hash.value_or("")});
  }
}

// ---------------------------------------------------------------------------
// Transfers
// ---------------------------------------------------------------------------

MediaLibrary::Job MediaLibrary::MakeJob(bool upload, std::string hash, std::string fileName, Kind kind, std::string path) {
  Job j;
  j.upload = upload;
  j.hash = std::move(hash);
  j.fileName = std::move(fileName);
  j.kind = kind;
  j.path = std::move(path);
  return j;
}

std::string MediaLibrary::QueueKey(const Job& job) {
  return (job.kind == Kind::Package ? "p:" : "m:") + job.hash;
}

// Under mu_.
void MediaLibrary::Enqueue(Job job) {
  if (!(job.upload ? queuedUploads_ : queuedDownloads_).insert(QueueKey(job)).second) return;
  job.generation = generation_;
  jobs_.push_back(std::move(job));
  transferCv_.notify_all();
}

void MediaLibrary::Upload(const std::string& hash) {
  std::lock_guard<std::mutex> lock(mu_);
  Enqueue(MakeJob(true, hash));
}

void MediaLibrary::Download(const media::Ref& ref) {
  std::lock_guard<std::mutex> lock(mu_);
  if (HasLocalLocked(ref.hash)) {
    results_.push_back(Result{false, ref.hash, true, {}});
    return;
  }
  Enqueue(MakeJob(false, ref.hash, ref.fileName));
}

void MediaLibrary::DownloadPluginFile(const media::Ref& ref) {
  std::lock_guard<std::mutex> lock(mu_);
  if (HasLocalLocked(ref.hash)) {
    results_.push_back(Result{false, ref.hash, true, {}});
    return;
  }
  Enqueue(MakeJob(false, ref.hash, ref.fileName, Kind::PluginFile));
}

void MediaLibrary::UploadPackage(const std::string& hash, const std::string& path) {
  std::lock_guard<std::mutex> lock(mu_);
  Enqueue(MakeJob(true, hash, {}, Kind::Package, path));
}

void MediaLibrary::DownloadPackage(const std::string& hash) {
  std::lock_guard<std::mutex> lock(mu_);
  Enqueue(MakeJob(false, hash, hash.substr(0, 12) + ".zip", Kind::Package));
}

void MediaLibrary::TransferLoop() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(mu_);
      for (;;) {
        if (stop_) return;
        const double now = Now();
        double next = std::numeric_limits<double>::infinity();
        auto ready = jobs_.end();
        for (auto it = jobs_.begin(); it != jobs_.end(); ++it) {
          if (it->retryAt <= now) {
            ready = it;
            break;
          }
          next = std::min(next, it->retryAt);
        }
        if (ready != jobs_.end()) {
          job = *ready;
          jobs_.erase(ready);
          break;
        }
        if (next == std::numeric_limits<double>::infinity()) transferCv_.wait(lock);
        else transferCv_.wait_for(lock, std::chrono::duration<double>(next - now));
      }
      current_.current = job.upload ? job.hash.substr(0, 12) : job.fileName;
      current_.currentUpload = job.upload;
      current_.currentDone = current_.currentTotal = 0;
    }

    const Outcome o = job.upload ? RunUpload(job) : RunDownload(job);

    std::lock_guard<std::mutex> lock(mu_);
    current_.current.clear();
    current_.currentDone = current_.currentTotal = 0;
    if (stop_) return;
    if (job.generation != generation_) continue;  // another session meanwhile
    if (o == Outcome::Retry) {
      job.backoff = job.backoff > 0 ? std::min(job.backoff * 2, kMaxBackoff) : 2;
      job.retryAt = Now() + job.backoff;
      jobs_.push_back(job);
      continue;
    }
    (job.upload ? queuedUploads_ : queuedDownloads_).erase(QueueKey(job));
    (job.kind == Kind::Package ? packageResults_ : results_)
        .push_back(Result{job.upload, job.hash, o == Outcome::Done, job.upload ? job.path : DestLocked(job)});
  }
}

MediaLibrary::Outcome MediaLibrary::RunUpload(const Job& job) {
  std::string base, token, path;
  Entry entry;
  {
    std::lock_guard<std::mutex> lock(mu_);
    base = httpBase_;
    token = token_;
    if (job.kind == Kind::Package) {
      path = job.path;
    } else {
      auto h = byHash_.find(job.hash);
      if (h == byHash_.end()) return Outcome::Failed;  // we never had it
      path = h->second;
      entry = byPath_[path];
    }
  }
  const auto st = Stat(path);
  if (!st) return Outcome::Failed;
  if (job.kind != Kind::Package && (st->size != entry.size || st->mtime != entry.mtime)) return Outcome::Failed;  // changed since
  const uint64_t size = st->size;
  const std::string url = base + (job.kind == Kind::Package ? "/packages/" : "/blobs/") + job.hash;

  ix::HttpClient http(false);
  auto prepare = [&](const std::string& verb) {
    auto args = http.createRequest(url, verb);
    args->extraHeaders["Authorization"] = "Bearer " + token;
    args->compress = false;
    args->connectTimeout = 15;
    args->transferTimeout = 1800;
    return args;
  };

  // Already there, or partly (an earlier attempt)?
  auto head = http.head(url, prepare(ix::HttpClient::kHead));
  if (!Ok(head)) return Outcome::Retry;
  if (head->statusCode == 200) return Outcome::Done;
  if (head->statusCode != 404) return Outcome::Retry;
  uint64_t offset = HeaderNumber(head, "Upload-Offset").value_or(0);

  std::ifstream f(P(path), std::ios::binary);
  if (!f) return Outcome::Failed;
  {
    std::lock_guard<std::mutex> lock(mu_);
    current_.current = media::BaseName(path);
    current_.currentTotal = size;
    current_.currentDone = offset;
  }
  for (int pieces = 0; pieces < 1000000 && !stop_; ++pieces) {
    const uint64_t start = std::min(offset, size);
    const uint64_t piece = std::min<uint64_t>(pieceSize_, size - start);
    auto args = prepare(ix::HttpClient::kPut);
    args->extraHeaders["Content-Type"] = "application/octet-stream";
    args->extraHeaders["Content-Range"] = "bytes " + std::to_string(start) + "-" +
                                          std::to_string(start + piece - (piece ? 1 : 0)) + "/" + std::to_string(size);
    args->bodySize = piece;
    args->onUploadCallback = [&](uint64_t off, char* buf, size_t cap) -> size_t {
      if (off >= piece) return 0;
      f.clear();
      f.seekg(std::streamoff(start + off));
      f.read(buf, std::streamsize(std::min<uint64_t>(cap, piece - off)));
      const auto n = size_t(std::max<std::streamsize>(f.gcount(), 0));
      std::lock_guard<std::mutex> lock(mu_);
      current_.currentDone = start + off + n;
      return n;
    };
    {
      std::lock_guard<std::mutex> lock(mu_);
      cancelRunning_ = &args->cancel;
    }
    auto r = http.request(url, ix::HttpClient::kPut, std::string(), args);
    {
      std::lock_guard<std::mutex> lock(mu_);
      cancelRunning_ = nullptr;
    }
    if (!Ok(r)) return Outcome::Retry;  // the server keeps what arrived; HEAD tells next time
    switch (r->statusCode) {
      case 200:
      case 201: return Outcome::Done;
      case 202:
      case 409: offset = HeaderNumber(r, "Upload-Offset").value_or(start + piece); break;
      case 413:  // too large for this server
      case 422:  // content does not match the hash: the file changed
        return Outcome::Failed;
      default: return Outcome::Retry;
    }
  }
  return Outcome::Retry;
}

MediaLibrary::Outcome MediaLibrary::RunDownload(const Job& job) {
  std::string base, token, dest;
  {
    std::lock_guard<std::mutex> lock(mu_);
    base = httpBase_;
    token = token_;
    dest = DestLocked(job);
  }
  const std::string url = base + (job.kind == Kind::Package ? "/packages/" : "/blobs/") + job.hash;
  const std::string part = dest + ".part";
  std::error_code ec;
  fs::create_directories(P(dest).parent_path(), ec);

  ix::HttpClient http(false);
  auto prepare = [&](const std::string& verb) {
    auto args = http.createRequest(url, verb);
    args->extraHeaders["Authorization"] = "Bearer " + token;
    args->compress = false;
    args->connectTimeout = 15;
    args->transferTimeout = 24 * 3600;
    return args;
  };

  auto head = http.head(url, prepare(ix::HttpClient::kHead));
  if (!Ok(head)) return Outcome::Retry;
  if (job.kind == Kind::Package && head->statusCode == 404) return Outcome::Failed;  // expired or withdrawn
  if (head->statusCode != 200) return Outcome::Retry;
  const auto total = HeaderNumber(head, "Content-Length");
  if (!total) return Outcome::Retry;

  uint64_t have = 0;
  if (const auto st = Stat(part)) have = st->size;
  if (have > *total) {
    fs::remove(P(part), ec);
    have = 0;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    current_.currentTotal = *total;
    current_.currentDone = have;
  }

  if (have < *total) {
    std::ofstream out(P(part), std::ios::binary | (have > 0 ? std::ios::app : std::ios::trunc));
    if (!out) return Outcome::Retry;
    auto args = prepare(ix::HttpClient::kGet);
    if (have > 0) args->extraHeaders["Range"] = "bytes=" + std::to_string(have) + "-";
    bool writeFailed = false;
    uint64_t got = 0;
    args->onChunkCallback = [&](const std::string& c) {
      out.write(c.data(), std::streamsize(c.size()));
      if (!out) {
        writeFailed = true;
        args->cancel = true;
        return;
      }
      got += c.size();
      std::lock_guard<std::mutex> lock(mu_);
      current_.currentDone = have + got;
    };
    {
      std::lock_guard<std::mutex> lock(mu_);
      cancelRunning_ = &args->cancel;
    }
    auto r = http.request(url, ix::HttpClient::kGet, std::string(), args);
    {
      std::lock_guard<std::mutex> lock(mu_);
      cancelRunning_ = nullptr;
    }
    out.close();
    if (writeFailed || !Ok(r)) return Outcome::Retry;  // what arrived stays in the .part file
    if (r->statusCode == 200 && have > 0) {          // the server ignored the range: start over
      fs::remove(P(part), ec);
      return Outcome::Retry;
    }
    if (r->statusCode != 200 && r->statusCode != 206 && r->statusCode != 416) return Outcome::Retry;
  }

  const auto st = Stat(part);
  if (!st || st->size != *total) return Outcome::Retry;
  const auto hash = HashFile(part, stop_);
  if (!hash) return Outcome::Retry;
  if (*hash != job.hash) {
    fs::remove(P(part), ec);
    return Outcome::Retry;
  }
  fs::remove(P(dest), ec);
  fs::rename(P(part), P(dest), ec);
  if (ec) return Outcome::Retry;
  const auto fin = Stat(dest);
  if (!fin) return Outcome::Retry;
  if (job.kind == Kind::Package) return Outcome::Done;  // not a media file: not in the cache
  std::lock_guard<std::mutex> lock(mu_);
  AddEntryLocked(dest, Entry{fin->size, fin->mtime, job.hash});
  return Outcome::Done;
}

// ---------------------------------------------------------------------------
// Main thread
// ---------------------------------------------------------------------------

void MediaLibrary::Poll(SyncEngine& engine) {
  std::vector<Result> batch;
  {
    std::lock_guard<std::mutex> lock(mu_);
    batch.swap(results_);
  }
  for (const auto& r : batch) {
    if (r.upload) engine.OnMediaUploaded(r.hash, r.ok);
    else if (r.ok) engine.OnMediaReady(r.hash);
  }
}

void MediaLibrary::PollPackages(PluginSync& plugins) {
  std::vector<Result> batch;
  {
    std::lock_guard<std::mutex> lock(mu_);
    batch.swap(packageResults_);
  }
  for (const auto& r : batch) {
    if (r.upload) plugins.OnPackageUploaded(r.hash, r.ok);
    else plugins.OnPackageDownloaded(r.hash, r.ok ? std::optional<std::string>(r.path) : std::nullopt);
  }
}

MediaProgress MediaLibrary::Progress() const {
  std::lock_guard<std::mutex> lock(mu_);
  MediaProgress p = current_;
  p.uploads = queuedUploads_.size();
  p.downloads = queuedDownloads_.size();
  p.hashing = hashPending_.size();
  return p;
}

}  // namespace reacollab::net
