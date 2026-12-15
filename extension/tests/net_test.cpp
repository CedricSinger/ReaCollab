// Integration test against a running reacollab-server:
//   REACOLLAB_TEST_SERVER=127.0.0.1:8740 reacollab_net_test
// Exits with 77 (skipped) when the variable is not set.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <random>
#include <string>
#include <thread>

#include "core/session_client.h"
#include "core/url.h"
#include "net/ws_transport.h"

using namespace reacollab;
using proto::ObjectRef;

namespace {

int g_failures = 0;
#define EXPECT(expr)                                                                   \
  do {                                                                                 \
    if (!(expr)) {                                                                     \
      std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #expr);   \
      ++g_failures;                                                                    \
    }                                                                                  \
  } while (0)

double Now() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct Peer {
  net::WsTransport transport;
  SessionClient client;
  explicit Peer(SessionClient::Timing t) : client(transport, Now, t) {}
  void Pump() {
    transport.Poll(client);
    client.Tick();
  }
};

// Pumps all peers until cond() holds or the timeout expires.
bool WaitFor(std::initializer_list<Peer*> peers, const std::function<bool()>& cond, double timeout = 5) {
  const double end = Now() + timeout;
  while (Now() < end) {
    for (Peer* p : peers) p->Pump();
    if (cond()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

}  // namespace

int main() {
  const char* server = std::getenv("REACOLLAB_TEST_SERVER");
  if (!server || !*server) {
    std::printf("REACOLLAB_TEST_SERVER not set: skipping\n");
    return 77;
  }
  const auto url = NormalizeServerUrl(server);
  if (!url) {
    std::fprintf(stderr, "invalid REACOLLAB_TEST_SERVER\n");
    return 2;
  }
  std::mt19937 rng(std::random_device{}());
  const std::string session = "nettest-" + std::to_string(rng() % 1000000);
  const std::string track = "{00000000-0000-0000-0000-000000000042}";
  const ObjectRef ref = ObjectRef::Track(track);

  SessionClient::Timing timing;
  timing.releaseGrace = 0.2;
  Peer alice(timing), bob(timing);

  // Wrong password for a session that does not exist yet -> failure, no retry.
  bob.client.Connect({url->ws, session, "Bob", "pw"});
  EXPECT(WaitFor({&bob}, [&] { return bob.client.State() == ConnState::Failed; }));

  alice.client.Connect({url->ws, session, "Alice", "pw", "", /*create=*/true});
  EXPECT(WaitFor({&alice}, [&] { return alice.client.State() == ConnState::Connected; }));
  bob.client.Connect({url->ws, session, "Bob", "pw"});
  EXPECT(WaitFor({&alice, &bob}, [&] {
    const auto* b = alice.client.FindUser(bob.client.UserId());
    return bob.client.State() == ConnState::Connected && b && b->online;
  }));

  const std::string bobId = bob.client.UserId();

  // Both select the same track: Alice first.
  alice.client.SetSelectedTracks({track});
  EXPECT(WaitFor({&alice, &bob}, [&] { return alice.client.HoldsLock(ref) && bob.client.LockHolder(ref); }));
  bob.client.SetSelectedTracks({track});
  EXPECT(WaitFor({&alice, &bob}, [&] { return !bob.client.IsLockPending(ref) && !bob.client.Notices().empty(); }));
  EXPECT(!bob.client.HoldsLock(ref));
  EXPECT(bob.client.LockHolder(ref) == alice.client.UserId());
  EXPECT(!bob.client.Notices().empty() && bob.client.Notices().back().holderName == "Alice");

  // Alice deselects: after the grace period Bob gets the lock automatically.
  alice.client.SetSelectedTracks({});
  EXPECT(WaitFor({&alice, &bob}, [&] { return bob.client.HoldsLock(ref); }));
  EXPECT(WaitFor({&alice, &bob}, [&] { return alice.client.LockHolder(ref) == bob.client.UserId(); }));

  // Presence reaches the other side.
  alice.client.SetPresence({"playing", 12.5, {}});
  EXPECT(WaitFor({&alice, &bob}, [&] {
    const auto* a = bob.client.FindUser(alice.client.UserId());
    return a && a->presence && a->presence->playState == "playing";
  }));

  // Bob disconnects cleanly: his lock is released right away and Alice sees him offline.
  bob.client.Disconnect();
  EXPECT(WaitFor({&alice}, [&] {
    const auto* b = alice.client.FindUser(bobId);
    return !alice.client.LockHolder(ref) && b && !b->online;
  }));

  alice.client.Disconnect();
  std::printf("%s\n", g_failures == 0 ? "net test passed" : "net test FAILED");
  return g_failures == 0 ? 0 : 1;
}
