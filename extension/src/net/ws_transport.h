#pragma once

// WebSocket transport on top of IXWebSocket. IXWebSocket runs its own network
// thread; its callbacks only enqueue events. Poll() delivers them on the
// caller's thread (REAPER's main thread). Never calls the REAPER API.
//
// Keepalive: REAPER does not run extension timers while a modal dialog is open or while it
// renders, so the main thread's pings stop. A helper thread then sends the keepalive message
// (after kKeepAliveInterval without any send), as long as Poll() ran within kMaxMainStall: a
// REAPER that really hangs still loses its session and its locks.

#include <atomic>
#include <condition_variable>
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
  void SetKeepAlive(const std::string& text) override;

  static constexpr double kKeepAliveInterval = 5;  // seconds without a send
  static constexpr double kMaxMainStall = 180;     // seconds without Poll()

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
  void KeepAliveLoop();
  static double Now();

  std::mutex mu_;
  std::deque<Event> events_;
  std::atomic<uint64_t> gen_{0};
  uint64_t closedGen_ = 0;
  std::shared_ptr<ix::WebSocket> ws_;  // replaced on the main thread only

  // Shared with the keepalive thread (under keepMu_).
  std::mutex keepMu_;
  std::condition_variable keepCv_;
  bool keepStop_ = false;
  std::shared_ptr<ix::WebSocket> keepWs_;
  std::string keepText_;
  std::atomic<double> lastSend_{0};
  std::atomic<double> lastPoll_{0};
  std::thread keepThread_;

  struct Closer {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };
  std::vector<Closer> closers_;
};

}  // namespace reacollab::net
