#include "net/blob_client.h"

#include <ixwebsocket/IXHttpClient.h>

namespace reacollab::net {

BlobClient::BlobClient() : http_(std::make_unique<ix::HttpClient>(/*async=*/true)) {}

BlobClient::~BlobClient() {
  http_.reset();  // stops and joins its thread (cancels a running transfer)
}

void BlobClient::Configure(const std::string& httpBase, const std::string& token) {
  base_ = httpBase;
  token_ = token;
}

void BlobClient::Fetch(const std::string& hash) {
  auto args = http_->createRequest(base_ + "/blobs/" + hash, ix::HttpClient::kGet);
  args->extraHeaders["Authorization"] = "Bearer " + token_;
  args->compress = false;
  args->connectTimeout = 15;
  args->transferTimeout = 600;
  http_->performRequest(args, [this, hash](const ix::HttpResponsePtr& r) {
    Result res{true, hash, std::nullopt, false};
    if (r && r->errorCode == ix::HttpErrorCode::Ok && r->statusCode == 200) {
      res.data = r->body;
      res.ok = true;
    }
    Push(std::move(res));
  });
}

void BlobClient::Store(const std::string& hash, const std::string& data) {
  auto args = http_->createRequest(base_ + "/blobs/" + hash, ix::HttpClient::kPut);
  args->extraHeaders["Authorization"] = "Bearer " + token_;
  args->extraHeaders["Content-Type"] = "application/octet-stream";
  args->body = data;
  args->compress = false;
  args->connectTimeout = 15;
  args->transferTimeout = 1800;
  http_->performRequest(args, [this, hash](const ix::HttpResponsePtr& r) {
    const bool ok = r && r->errorCode == ix::HttpErrorCode::Ok && (r->statusCode == 200 || r->statusCode == 201);
    Push(Result{false, hash, std::nullopt, ok});
  });
}

void BlobClient::Push(Result r) {
  std::lock_guard<std::mutex> lock(mu_);
  results_.push_back(std::move(r));
}

void BlobClient::Poll(SyncEngine& engine) {
  std::vector<Result> batch;
  {
    std::lock_guard<std::mutex> lock(mu_);
    batch.swap(results_);
  }
  for (auto& r : batch) {
    if (r.fetch) engine.OnBlobFetched(r.hash, std::move(r.data));
    else engine.OnBlobStored(r.hash, r.ok);
  }
}

}  // namespace reacollab::net
