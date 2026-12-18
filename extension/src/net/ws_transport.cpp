#include "net/ws_transport.h"

#include <chrono>

#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>

namespace reacollab::net {

WsTransport::WsTransport() {
  ix::initNetSystem();
  lastPoll_ = Now();
  keepThread_ = std::thread([this] { KeepAliveLoop(); });
}

WsTransport::~WsTransport() {
  {
    std::lock_guard<std::mutex> lock(keepMu_);
    keepStop_ = true;
    keepWs_.reset();
  }
  keepCv_.notify_all();
  if (keepThread_.joinable()) keepThread_.join();
  RetireCurrent();
  JoinFinishedClosers(/*all=*/true);
  ix::uninitNetSystem();
}

void WsTransport::Open(const std::string& url) {
  RetireCurrent();
  const uint64_t gen = ++gen_;

  auto ws = std::make_unique<ix::WebSocket>();
  ws->setUrl(url);
  ws->disableAutomaticReconnection();  // SessionClient handles reconnects (with a fresh hello)
  ws->setHandshakeTimeout(10);
  ws->setOnMessageCallback([this, gen](const ix::WebSocketMessagePtr& msg) {
    switch (msg->type) {
      case ix::WebSocketMessageType::Open:
        Push({gen, Kind::Opened, {}});
        break;
      case ix::WebSocketMessageType::Message:
        if (!msg->binary) Push({gen, Kind::Message, msg->str});
        break;
      case ix::WebSocketMessageType::Close:
        Push({gen, Kind::Closed, msg->closeInfo.reason});
        break;
      case ix::WebSocketMessageType::Error:
        Push({gen, Kind::Closed, msg->errorInfo.reason});
        break;
      default:
        break;
    }
  });
  ws->start();
  ws_ = std::move(ws);
}

double WsTransport::Now() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void WsTransport::SetKeepAlive(const std::string& text) {
  std::lock_guard<std::mutex> lock(keepMu_);
  keepText_ = text;
  keepWs_ = text.empty() ? nullptr : ws_;
}

void WsTransport::KeepAliveLoop() {
  std::unique_lock<std::mutex> lock(keepMu_);
  while (!keepStop_) {
    keepCv_.wait_for(lock, std::chrono::seconds(1));
    if (keepStop_ || !keepWs_ || keepText_.empty()) continue;
    const double now = Now();
    if (now - lastSend_.load() < kKeepAliveInterval || now - lastPoll_.load() > kMaxMainStall) continue;
    if (keepWs_->getReadyState() != ix::ReadyState::Open) continue;
    keepWs_->sendText(keepText_);  // thread-safe in IXWebSocket
    lastSend_ = now;
  }
}

void WsTransport::Close() {
  ++gen_;  // drop pending and future events of the old connection
  RetireCurrent();
}

void WsTransport::Send(const std::string& text) {
  if (!ws_) return;
  ws_->sendText(text);  // IXWebSocket::sendText is thread-safe
  lastSend_ = Now();
}

void WsTransport::Push(Event e) {
  std::lock_guard<std::mutex> lock(mu_);
  events_.push_back(std::move(e));
}

void WsTransport::Poll(SessionClient& client) {
  lastPoll_ = Now();
  JoinFinishedClosers(/*all=*/false);
  std::deque<Event> batch;
  {
    std::lock_guard<std::mutex> lock(mu_);
    batch.swap(events_);
  }
  for (auto& e : batch) {
    // Handlers may open or close connections; re-check the generation each time.
    if (e.gen != gen_.load() || e.gen == closedGen_) continue;
    switch (e.kind) {
      case Kind::Opened:
        client.OnOpen();
        break;
      case Kind::Message:
        client.OnMessage(e.text);
        break;
      case Kind::Closed:
        closedGen_ = e.gen;  // an error may be followed by a close: report only once
        client.OnClosed(e.text);
        break;
    }
  }
}

// stop() is synchronous (close handshake, thread join), so it runs on a helper
// thread to keep REAPER's main thread responsive.
void WsTransport::RetireCurrent() {
  {
    std::lock_guard<std::mutex> lock(keepMu_);  // no keepalive on the next connection until it is set again
    keepWs_.reset();
    keepText_.clear();
  }
  if (!ws_) return;
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<ix::WebSocket> ws(std::move(ws_));
  closers_.push_back({std::thread([ws, done] {
                        ws->stop();
                        done->store(true);
                      }),
                      done});
}

void WsTransport::JoinFinishedClosers(bool all) {
  for (auto it = closers_.begin(); it != closers_.end();) {
    if (all || it->done->load()) {
      if (it->thread.joinable()) it->thread.join();
      it = closers_.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace reacollab::net
