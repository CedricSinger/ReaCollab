#pragma once

// HTTP blob client (GET/PUT /blobs/{hash}) on IXWebSocket's async HttpClient, which runs
// requests one after another on its own thread. Results are queued and handed to the
// sync engine on the main thread by Poll().

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/sync_engine.h"

namespace ix {
class HttpClient;
}

namespace reacollab::net {

class BlobClient : public BlobTransfer {
 public:
  BlobClient();
  ~BlobClient() override;

  // httpBase: e.g. "http://host:8740" (from NormalizeServerUrl). Main thread.
  void Configure(const std::string& httpBase, const std::string& token);

  void Fetch(const std::string& hash) override;
  void Store(const std::string& hash, const std::string& data) override;

  void Poll(SyncEngine& engine);

 private:
  struct Result {
    bool fetch = true;
    std::string hash;
    std::optional<std::string> data;  // fetch: body on success
    bool ok = false;
  };
  void Push(Result r);

  std::string base_;
  std::string token_;
  std::mutex mu_;
  std::vector<Result> results_;
  std::unique_ptr<ix::HttpClient> http_;  // last: its thread calls Push()
};

}  // namespace reacollab::net
