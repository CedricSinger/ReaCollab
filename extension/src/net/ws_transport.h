#pragma once

// WebSocket transport on top of IXWebSocket. IXWebSocket runs its own network
// thread; its callbacks only enqueue events. Poll() delivers them on the
// caller's thread (REAPER's main thread). Never calls the REAPER API.

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/session_client.h"

namespace ix {
class WebSocket;
}

namespace reacollab::net {

class WsTransport final : public Transport {
 public:
  WsTransport();
  ~WsTransport() override;
  WsTransport(const WsTransport&) = delete;
  WsTransport& operator=(const WsTransport&) = delete;

  void Open(const std::string& url) override;
  void Close() override;
  void Send(const std::string& text) override;

  // Delivers queued events of the current connection to client.
  void Poll(SessionClient& client);

 private:
  enum class Kind { Opened, Message, Closed };
  struct Event {
    uint64_t gen;
    Kind kind;
    std::string text;
  };

  void Push(Event e);
  void RetireCurrent();
  void JoinFinishedClosers(bool all);

  std::mutex mu_;
  std::deque<Event> events_;
  std::atomic<uint64_t> gen_{0};
  uint64_t closedGen_ = 0;
  std::unique_ptr<ix::WebSocket> ws_;

  struct Closer {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };
  std::vector<Closer> closers_;
};

}  // namespace reacollab::net
