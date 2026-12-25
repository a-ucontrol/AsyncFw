// Tests-main2: DataArrayTcp client/server + AddressResolver suite.
//
// Client-side contract:
//   - connectToHost() is async and never blocks the caller.
//   - Failed connects settle to Unconnected; socket stays reconnectable.
//   - accept-close and partial-frame-close settle to Unconnected.
//   - Destroying the last socket reaps the worker thread.
//   - reconnectTimeout == 0 disables auto-reconnect.
//   - quit() from any thread synchronously tears the pool down on owner.
//
// Server-side contract:
//   - DataArrayTcpServer listens, accepts, round-trips a frame, and
//     tears down cleanly (listener closed, workers self-reap, no leaks).
//   - Destroying a DataArrayTcpServer while a live socket is held by a
//     worker MUST NOT leave the worker running after ~disconnected (the
//     UAF window closed by ~DataArrayTcpServer::quit() plus the trailing
//     barrier in AbstractThreadPool::quit()).
//
// sockets() contract (new public API on DataArrayAbstractTcp):
//   - int sockets()                -> count of live sockets across workers
//   - template <T> sockets(T f)    -> visitor on each worker, count
//   - visitor runs on the worker thread (sockets_ is only stable there)
//   - sockets() takes ownership of the internal Invocable wrapper
//   - socket pointers passed to the visitor are valid only inside the call
//   - sockets() is safe to call from any thread: it runs the pool-level
//     enumeration on the owner, copies the worker list under the pool
//     mutex, then synchronously visits each worker to read its sockets_.
//
// State-observation notes
// -----------------------
// DataArraySocket::stateChanged and ::received are `protected` -- they are
// connection targets of DataArrayAbstractTcp / DataArrayTcpClient, not of
// application code. The pool-level connectors re-emit the same events:
//   - DataArrayTcpClient::connectionStateChanged(const DataArraySocket *)
//   - DataArrayTcpClient::received(const DataArraySocket *,
//                                  DataArraySocket::ReceivedData, uint32_t)
//   - DataArrayTcpServer::received(...) -- same shape
// Tests subscribe to the pool connectors and filter by socket pointer.
//
// DataArraySocket::stateEvent() suppresses the Connecting state -- it calls
// stateChanged() only for Connected, Active, and Unconnected. On a FAILED
// connect there is no Connected/Active phase, so the only stateChanged a
// subscriber ever observes is exactly one Unconnected. A "left/back" pattern
// (expect a non-Unconnected first, then Unconnected) is therefore wrong for
// failed connects -- `left` never fires and the test hangs on timeout.
//
// The robust signal for "connect attempt settled" is: the count of
// stateChanged(Unconnected) fires increased since just before the connect
// was issued. All cycle tests below observe that.
//
// Note about connectionStateChanged's argument: it delivers only the socket
// pointer, not the new State value. Subscribers that need the state must
// read socket->state() (public, atomic).
//
// Threading layout:
//   - all DataArrayTcpClient / DataArrayTcpServer instances are created on
//     `poolOwner`, so their `thread_` is poolOwner. Every deferred
//     socketStateChanged / received delivery lands on poolOwner's queue.
//   - poolOwner's exec() runs for the whole test, so deferred tasks are
//     drained as soon as they are queued.
//   - destructing a client / server from poolOwner (via poolOwner.invoke)
//     drains prior tasks before the destructor runs, so the framework's
//     FunctionConnector members are still alive when late tasks execute.
//     Destroying from a non-owner thread without a barrier would be a
//     use-after-free of the connector (see MiscExample history).

#include <cstring>
#ifndef _WIN32
  #include <arpa/inet.h>
  #include <netinet/in.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <unistd.h>
  #include <ares.h>
#endif

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <filesystem>
#include <fstream>

#include <AsyncFw/ThreadPool>
#include <AsyncFw/Thread>
#include <AsyncFw/LogStream>
#include <AsyncFw/DataArray>
#include <AsyncFw/DataArrayTcpClient>
#include <AsyncFw/DataArrayTcpServer>
#include <AsyncFw/DataArraySocket>
#include <AsyncFw/PollNotifier>
#include <AsyncFw/AddressResolver>
#include <AsyncFw/Timer>
#include <AsyncFw/HttpServer>
#include <AsyncFw/RrdServer>
#include <AsyncFw/RrdClient>

#include "../core/endian.hpp"

using namespace AsyncFw;

namespace {

void log_output(const LogStream::Message &message, uint8_t flags) {
  if ((message.type & 0x07) > 5) return;
  LogStream::console_output(message, flags);
}

std::atomic<int> g_failed {0};
std::atomic<int> g_total {0};

#define EXPECT(cond)                                                                        \
  do {                                                                                      \
    ++g_total;                                                                              \
    if (!(cond)) {                                                                          \
      ++g_failed;                                                                           \
      lsError() << LogStream::Color::Red << "FAIL" << __FILE__ << ':' << __LINE__ << #cond; \
    }                                                                                       \
  } while (0)

#define EXPECT_MSG(cond, msg)                                                                                 \
  do {                                                                                                        \
    ++g_total;                                                                                                \
    if (!(cond)) {                                                                                            \
      ++g_failed;                                                                                             \
      lsError() << LogStream::Color::Red << "FAIL" << __FILE__ << ':' << __LINE__ << #cond << " — " << (msg); \
    }                                                                                                         \
  } while (0)

template <typename F>
bool wait_for(F pred, int ms = 2000) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return pred();
}

// Waits until the counter grows past `before`. See file header: on a failed
// connect this is the only reliable "settled" signal, because stateChanged
// never fires for the intermediate Connecting state.
bool waitForUnconnectedFires(std::atomic<int> &counter, int before, int ms = 2000) {
  return wait_for([&] { return counter.load() > before; }, ms);
}

int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// ---------------------------------------------------------------------------
// AddressLedger — test-side diagnostic for heap address reuse across
// iterations. Not part of the framework; purely observational.
// ---------------------------------------------------------------------------
struct AddressLedger {
  std::mutex m;
  std::map<const void *, int> created;
  std::map<const void *, int> destroyed;

  void onCreate(const void *p, int iter) {
    std::lock_guard<std::mutex> l(m);
    auto it = created.find(p);
    if (it != created.end() && !destroyed.count(p)) { lsWarning() << "ADDRESS REUSE on create: " << p << " created in iter " << it->second << ", reused in iter " << iter << " while previous still live"; }
    created[p] = iter;
    destroyed.erase(p);
  }
  void onDestroy(const void *p, int iter) {
    std::lock_guard<std::mutex> l(m);
    if (destroyed.count(p)) { lsWarning() << "DOUBLE DESTROY observed for " << p << " at iter " << iter << " (previously " << destroyed[p] << ")"; }
    destroyed[p] = iter;
  }
  ~AddressLedger() {
    std::lock_guard<std::mutex> l(m);
    for (auto &kv : created) {
      if (!destroyed.count(kv.first)) { lsWarning() << "SOCKET LEAK: " << kv.first << " created in iter " << kv.second << " never destroyed"; }
    }
  }
};
AddressLedger g_ledger;

// Move-only functor for the sockets() move-only probe.
struct CountingFunctor {
  std::atomic<int> *counter;

  explicit CountingFunctor(std::atomic<int> *c) : counter(c) {}

  CountingFunctor(const CountingFunctor &) = delete;
  CountingFunctor &operator=(const CountingFunctor &) = delete;
  CountingFunctor(CountingFunctor &&) = default;
  CountingFunctor &operator=(CountingFunctor &&) = default;

  void operator()(const DataArraySocket *) const { counter->fetch_add(1); }
};

#ifndef _WIN32

// Raw POSIX listener used to drive specific client-side transitions.
//   mode 1: accept() then immediate close(fd).
//   mode 2: partial DataArraySocket frame, then close(fd).
struct RawServer {
  int listen_fd = -1;
  uint16_t port = 0;
  std::atomic<bool> stop {false};
  std::thread thread;

  bool start(int mode) {
    listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return false;
    int one = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in sa {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (::bind(listen_fd, (sockaddr *)&sa, sizeof(sa)) < 0) return false;
    if (::listen(listen_fd, 8) < 0) return false;
    socklen_t len = sizeof(sa);
    if (::getsockname(listen_fd, (sockaddr *)&sa, &len) < 0) return false;
    port = ntohs(sa.sin_port);
    thread = std::thread([this, mode]() {
      while (!stop.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        timeval tv {0, 50 * 1000};
        if (::select(listen_fd + 1, &rfds, nullptr, nullptr, &tv) > 0) {
          int fd = ::accept(listen_fd, nullptr, nullptr);
          if (fd < 0) continue;
          if (mode == 1) {
            ::close(fd);
          } else if (mode == 2) {
            uint32_t size = 1024 * 1024;
            uint32_t id = 0;
            uint8_t hdr[8];
            std::memcpy(hdr, &size, 4);
            std::memcpy(hdr + 4, &id, 4);
            (void)!::write(fd, hdr, sizeof(hdr));
            (void)!::write(fd, "0123456789abcdef", 16);
            ::close(fd);
          }
        }
      }
    });
    return true;
  }

  ~RawServer() {
    stop = true;
    if (thread.joinable()) thread.join();
    if (listen_fd >= 0) ::close(listen_fd);
  }
};

// ============================================================================
// connectToHost() is async and never blocks the caller.
// ============================================================================
void test_da_connect_is_async(DataArrayTcpClient &client) {
  lsNotice() << "=== connectToHost() is async ===";
  DataArraySocket *socket = client.createSocket();
  g_ledger.onCreate(socket, 0);
  int64_t t0 = now_ms();
  client.connectToHost(socket, "192.0.2.1", 12345);
  int64_t elapsed = now_ms() - t0;
  EXPECT_MSG(elapsed <= 50, "connectToHost blocked for " + std::to_string(elapsed) + "ms");
  client.destroySocket(socket);
  g_ledger.onDestroy(socket, 0);
}

// ============================================================================
// Failed connect settles to Unconnected; socket stays reconnectable.
// ============================================================================
void test_da_reconnect_after_failed_connect(DataArrayTcpClient &client) {
  lsNotice() << "=== reconnect after failed connect ===";
  DataArraySocket *socket = client.createSocket();
  g_ledger.onCreate(socket, 100);

  std::atomic<int> unconnCount {0};
  std::atomic<int> foreign {0};
  FunctionConnectionGuard g = client.connectionStateChanged.connect([&, socket](const DataArraySocket *s) {
    lsTrace() << "reconnect-cycle delivery s=" << s << " state=" << static_cast<int>(s->state()) << " expect=" << socket;
    if (s != socket) {
      ++foreign;
      lsWarning() << "reconnect-cycle FOREIGN s=" << s << " state=" << static_cast<int>(s->state()) << " (expected " << socket << ")";
      return;
    }
    if (s->state() == AbstractSocket::State::Unconnected) unconnCount.fetch_add(1);
  });

  auto runCycle = [&](const char *label, const char *addr, uint16_t port) -> bool {
    const int before = unconnCount.load();
    client.connectToHost(socket, addr, port);
    const bool ok = waitForUnconnectedFires(unconnCount, before, 2000);
    if (!ok) {
      lsError() << label << " did not settle;"
                << " state=" << static_cast<int>(socket->state()) << " unconnCount(before=" << before << ", now=" << unconnCount.load() << ")"
                << " foreign=" << foreign.load();
    }
    return ok;
  };

  EXPECT_MSG(runCycle("first (unroutable)", "192.0.2.1", 12345), "first connect did not settle");
  EXPECT_MSG(runCycle("second (refused)", "127.0.0.1", 1), "second connect did not settle");

  client.thread()->invoke([]() {}, true);
  g = {};
  client.destroySocket(socket);
  g_ledger.onDestroy(socket, 100);
}

// ============================================================================
// accept-close stress.
// ============================================================================
void test_da_rapid_accept_close(DataArrayTcpClient &client) {
  lsNotice() << "=== rapid accept-close stress ===";
  RawServer server;
  if (!server.start(1)) {
    EXPECT_MSG(false, "server start failed");
    return;
  }

  int stuck = 0;
  int foreignTotal = 0;
  constexpr int kIters = 300;

  for (int i = 0; i < kIters; ++i) {
    DataArraySocket *socket = client.createSocket();
    g_ledger.onCreate(socket, i);

    // State живёт в куче. Поздняя эмиссия из _il-снимка в operator()
    // держит свою копию shared_ptr -> состояние не умирает вместе с
    // итерацией, и stack-reuse (TSAN: "Previous write ... Location is
    // stack of thread T2") больше не создаёт гонку.
    struct State {
      std::atomic<int> unconnCount {0};
      std::atomic<int> foreign {0};
      const DataArraySocket *expected = nullptr;
    };
    auto state = std::make_shared<State>();
    state->expected = socket;

    FunctionConnectionGuard g = client.connectionStateChanged.connect([state, i](const DataArraySocket *s) {
      if (s != state->expected) {
        state->foreign.fetch_add(1, std::memory_order_relaxed);
        lsWarning() << "rapid iter" << i << " FOREIGN s=" << s << " state=" << static_cast<int>(s->state()) << " (expected " << state->expected << ")";
        return;
      }
      if (s->state() == AbstractSocket::State::Unconnected) state->unconnCount.fetch_add(1, std::memory_order_relaxed);
    });

    client.connectToHost(socket, "127.0.0.1", server.port);

    const bool settled = waitForUnconnectedFires(state->unconnCount, 0, 500);

    if (!settled) {
      ++stuck;
      lsError() << "rapid iter" << i << " did not settle in 500ms,"
                << " selfState=" << static_cast<int>(socket->state()) << " unconnCount=" << state->unconnCount.load() << " foreign=" << state->foreign.load() << " socket=" << socket;
    }
    foreignTotal += state->foreign.load();

    g = {};
    client.destroySocket(socket);
    g_ledger.onDestroy(socket, i);
  }

  lsNotice() << "rapid accept-close summary: stuck=" << stuck << "/" << kIters << " foreign deliveries=" << foreignTotal;
  EXPECT_MSG(stuck == 0, "stuck=" + std::to_string(stuck) + "/" + std::to_string(kIters) + " foreign=" + std::to_string(foreignTotal));
}

// ============================================================================
// Partial frame then close.
// ============================================================================
void test_da_partial_frame_close(DataArrayTcpClient &client) {
  lsNotice() << "=== partial frame then close ===";
  RawServer server;
  if (!server.start(2)) {
    EXPECT_MSG(false, "server start failed");
    return;
  }

  DataArraySocket *socket = client.createSocket();
  g_ledger.onCreate(socket, 200);
  std::atomic<int> unconnCount {0};
  std::atomic<bool> gotCompleteFrame {false};
  std::atomic<int> foreign {0};

  FunctionConnectionGuardList guards;
  guards += client.connectionStateChanged.connect([&, socket](const DataArraySocket *s) {
    lsTrace() << "partial-frame delivery s=" << s << " state=" << static_cast<int>(s->state()) << " expect=" << socket;
    if (s != socket) {
      ++foreign;
      lsWarning() << "partial-frame FOREIGN s=" << s << " state=" << static_cast<int>(s->state());
      return;
    }
    if (s->state() == AbstractSocket::State::Unconnected) unconnCount.fetch_add(1);
  });
  guards += client.received.connect([&, socket](const DataArraySocket *s, DataArraySocket::ReceivedData, uint32_t) {
    if (s != socket) return;
    gotCompleteFrame.store(true);
  });

  client.connectToHost(socket, "127.0.0.1", server.port);

  const bool settled = waitForUnconnectedFires(unconnCount, 0, 2000);
  client.thread()->invoke([]() {}, true);

  EXPECT_MSG(settled,
             "socket did not settle within 2000ms;"
             " state=" +
                 std::to_string(static_cast<int>(socket->state())) + " unconnCount=" + std::to_string(unconnCount.load()) + " foreign=" + std::to_string(foreign.load()));
  EXPECT_MSG(!gotCompleteFrame.load(), "complete frame delivered — scenario void");

  guards.clear();
  client.destroySocket(socket);
  g_ledger.onDestroy(socket, 200);
}

// ============================================================================
// Destroying the last socket reaps the worker thread.
// ============================================================================
void test_da_pool_teardown_on_last_socket(DataArrayTcpClient &client) {
  lsNotice() << "=== pool teardown on last socket ===";
  RawServer server;
  if (!server.start(1)) {
    EXPECT_MSG(false, "server start failed");
    return;
  }

  DataArraySocket *socket = client.createSocket();
  g_ledger.onCreate(socket, 300);
  client.connectToHost(socket, "127.0.0.1", server.port);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  client.destroySocket(socket);
  g_ledger.onDestroy(socket, 300);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  size_t n = client.threads()->size();
  EXPECT_MSG(n == 0, "threads_=" + std::to_string(n) + " after destroying the last socket");
}

// ============================================================================
// Pool is reusable after full teardown.
// ============================================================================
void test_da_pool_reuse_after_teardown(DataArrayTcpClient &client) {
  lsNotice() << "=== pool reuse after teardown ===";
  RawServer server;
  if (!server.start(1)) {
    EXPECT_MSG(false, "server start failed");
    return;
  }

  DataArraySocket *s1 = client.createSocket();
  g_ledger.onCreate(s1, 400);
  client.connectToHost(s1, "127.0.0.1", server.port);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  client.destroySocket(s1);
  g_ledger.onDestroy(s1, 400);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  DataArraySocket *s2 = client.createSocket();
  g_ledger.onCreate(s2, 401);
  EXPECT_MSG(s2 != nullptr, "createSocket returned nullptr after teardown");
  if (!s2) return;

  std::atomic<int> unconnCount {0};
  std::atomic<int> foreign {0};
  FunctionConnectionGuard g = client.connectionStateChanged.connect([&, s2](const DataArraySocket *s) {
    if (s != s2) {
      ++foreign;
      lsWarning() << "pool-reuse FOREIGN s=" << s << " state=" << static_cast<int>(s->state()) << " (expected " << s2 << ")";
      return;
    }
    if (s->state() == AbstractSocket::State::Unconnected) unconnCount.fetch_add(1);
  });

  client.connectToHost(s2, "127.0.0.1", server.port);
  const bool ok = waitForUnconnectedFires(unconnCount, 0, 2000);
  client.thread()->invoke([]() {}, true);

  EXPECT_MSG(ok,
             "fresh socket did not settle;"
             " state=" +
                 std::to_string(static_cast<int>(s2->state())) + " unconnCount=" + std::to_string(unconnCount.load()) + " foreign=" + std::to_string(foreign.load()));
  g = {};
  client.destroySocket(s2);
  g_ledger.onDestroy(s2, 401);
}

// ============================================================================
// state sequence on accept-close (diagnostic, 500 iterations).
// ============================================================================
void test_da_state_sequence(DataArrayTcpClient &client) {
  lsNotice() << "=== state sequence on accept-close ===";
  RawServer server;
  if (!server.start(1)) {
    EXPECT_MSG(false, "server start failed");
    return;
  }

  int badIterations = 0;
  int foreignTotal = 0;
  int noDelivery = 0;
  int resurrected = 0;
  constexpr int kIters = 500;

  for (int i = 0; i < kIters; ++i) {
    DataArraySocket *socket = client.createSocket();
    g_ledger.onCreate(socket, i);

    struct State {
      std::atomic<int> unconnCount {0};
      std::atomic<int> foreign {0};
      std::atomic<int> selfNonUnconn {0};
      const DataArraySocket *expected = nullptr;
    };
    auto state = std::make_shared<State>();
    state->expected = socket;

    FunctionConnectionGuard g = client.connectionStateChanged.connect([state, i](const DataArraySocket *s) {
      const int st = static_cast<int>(s->state());
      lsTrace() << "state-seq iter" << i << " delivery s=" << s << " state=" << st << " expect=" << state->expected;
      if (s != state->expected) {
        state->foreign.fetch_add(1, std::memory_order_relaxed);
        lsWarning() << "state-seq iter" << i << " FOREIGN s=" << s << " state=" << st << " (expected " << state->expected << ")";
        return;
      }
      if (s->state() == AbstractSocket::State::Unconnected) {
        state->unconnCount.fetch_add(1, std::memory_order_relaxed);
      } else {
        state->selfNonUnconn.fetch_add(1, std::memory_order_relaxed);
        lsDebug() << "state-seq iter" << i << " self delivery with non-Unconnected state=" << st;
      }
    });

    client.connectToHost(socket, "127.0.0.1", server.port);

    const bool settled = waitForUnconnectedFires(state->unconnCount, 0, 500);

    const int fc = state->foreign.load();
    const int uc = state->unconnCount.load();
    const bool bad = !settled || uc == 0 || socket->state() != AbstractSocket::State::Unconnected;

    if (bad) {
      ++badIterations;
      foreignTotal += fc;
      if (uc == 0) ++noDelivery;
      if (fc == 0 && uc > 0 && socket->state() != AbstractSocket::State::Unconnected) ++resurrected;

      lsError() << "state-seq iter" << i << " settled=" << settled << " unconnCount=" << uc << " foreign=" << fc << " selfNonUnconn=" << state->selfNonUnconn.load() << " finalState=" << static_cast<int>(socket->state()) << " socket=" << socket;

      if (fc > 0) {
        lsError() << "state-seq iter" << i << " => FOREIGN delivery observed";
      } else if (uc == 0) {
        lsError() << "state-seq iter" << i << " => self Unconnected never delivered";
      } else {
        lsError() << "state-seq iter" << i << " => self Unconnected delivered but state is not Unconnected";
      }
    }

    g = {};
    client.destroySocket(socket);
    g_ledger.onDestroy(socket, i);
  }

  lsNotice() << "state sequence summary: bad=" << badIterations << "/" << kIters << " foreign=" << foreignTotal << " noDelivery=" << noDelivery << " resurrected=" << resurrected;

  EXPECT_MSG(badIterations == 0, std::to_string(badIterations) + " of " + std::to_string(kIters) + " iterations did not settle in Unconnected (foreign=" + std::to_string(foreignTotal) + " noDelivery=" + std::to_string(noDelivery) + " resurrected=" + std::to_string(resurrected) + ")");
}

// ============================================================================
// reconnectTimeout == 0 disables auto-reconnect.
// ============================================================================
void test_da_no_reconnect_with_zero_timeout(DataArrayTcpClient &client) {
  lsNotice() << "=== no auto-reconnect (reconnectTimeout == 0) ===";
  DataArraySocket *socket = client.createSocket();
  g_ledger.onCreate(socket, 500);

  std::atomic<int> transitionCount {0};
  FunctionConnectionGuard g = client.connectionStateChanged.connect([&, socket](const DataArraySocket *s) {
    if (s != socket) {
      lsWarning() << "no-reconnect FOREIGN s=" << s << " state=" << static_cast<int>(s->state()) << " (expected " << socket << ")";
      return;
    }
    ++transitionCount;
  });

  client.connectToHost(socket, "127.0.0.1", 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  client.thread()->invoke([]() {}, true);

  const int n = transitionCount.load();
  g = {};

  EXPECT_MSG(socket->state() == AbstractSocket::State::Unconnected, "socket did not settle to Unconnected; state=" + std::to_string(static_cast<int>(socket->state())));
  EXPECT_MSG(n <= 3, "too many state transitions (" + std::to_string(n) + ") — reconnect likely active");
  client.destroySocket(socket);
  g_ledger.onDestroy(socket, 500);
}

// ============================================================================
// DataArrayTcpServer: listen / accept / roundtrip.
// ============================================================================
void test_tcp_server_roundtrip(AbstractThread *serverOwner, DataArrayTcpClient &client) {
  lsNotice() << "=== DataArrayTcpServer roundtrip ===";
  const uint16_t port = 18999;

  std::atomic<DataArrayTcpServer *> serverPtr {nullptr};
  serverOwner->invoke([&serverPtr]() { serverPtr = new DataArrayTcpServer("DataArrayTcpServerMisc"); }, true);
  DataArrayTcpServer *server = serverPtr.load();
  EXPECT_MSG(server != nullptr, "server allocation failed");
  if (!server) return;

  DataArraySocket *cs = client.createSocket();
  g_ledger.onCreate(cs, 600);
  EXPECT_MSG(cs != nullptr, "client.createSocket() failed");
  if (!cs) {
    serverOwner->invoke([&]() { delete server; }, true);
    return;
  }

  std::atomic<bool> active {false};
  std::atomic<int> clientRecv {0};
  std::atomic<uint32_t> clientRecvId {0xFFFFFFFFu};
  std::atomic<int> serverRecv {0};
  std::atomic<uint32_t> serverRecvId {0xFFFFFFFFu};
  std::atomic<int> foreign {0};
  std::mutex serverMutex;
  std::string serverPayload;

  FunctionConnectionGuardList guards;
  guards += client.connectionStateChanged.connect([&, cs](const DataArraySocket *s) {
    if (s != cs) {
      ++foreign;
      lsWarning() << "roundtrip FOREIGN s=" << s << " state=" << static_cast<int>(s->state()) << " (expected " << cs << ")";
      return;
    }
    if (cs->state() == AbstractSocket::State::Active) active.store(true);
  });
  guards += client.received.connect([&, cs](const DataArraySocket *s, DataArraySocket::ReceivedData, uint32_t id) {
    if (s != cs) return;
    clientRecvId = id;
    ++clientRecv;
  });
  guards += server->received.connect([&](const DataArraySocket *s, DataArraySocket::ReceivedData d, uint32_t id) {
    {
      std::lock_guard<std::mutex> l(serverMutex);
      serverPayload.assign(d->begin(), d->end());
    }
    serverRecvId = id;
    ++serverRecv;
    const_cast<DataArraySocket *>(s)->transmit(*d, id + 100);
  });

  std::atomic<bool> listenOk {false};
  serverOwner->invoke([&]() { listenOk = server->listen("127.0.0.1", port); }, true);
  EXPECT_MSG(listenOk.load(), "server.listen(" + std::to_string(port) + ") failed");

  if (listenOk.load()) {
    client.connectToHost(cs, "127.0.0.1", port);
    const bool gotActive = wait_for([&] { return active.load(); }, 3000);
    EXPECT_MSG(gotActive, "client did not reach Active; state=" + std::to_string(static_cast<int>(cs->state())));

    if (gotActive) {
      cs->transmit(DataArray("hello"), 42);

      const bool gotServerRecv = wait_for([&] { return serverRecv.load() >= 1; }, 2000);
      EXPECT_MSG(gotServerRecv, "server did not receive within 2s");

      if (gotServerRecv) {
        std::lock_guard<std::mutex> l(serverMutex);
        EXPECT_MSG(serverPayload == "hello", "server payload='" + serverPayload + "'");
      }
      EXPECT_MSG(serverRecvId.load() == 42u, "server id=" + std::to_string(serverRecvId.load()) + " (expected 42)");

      const bool gotClientRecv = wait_for([&] { return clientRecvId.load() == 142u; }, 2000);
      EXPECT_MSG(gotClientRecv,
                 "client did not receive expected echo (id=142) within 2s;"
                 " clientRecv=" +
                     std::to_string(clientRecv.load()) + " clientRecvId=" + std::to_string(clientRecvId.load()));
    }
  }

  guards.clear();
  client.destroySocket(cs);
  g_ledger.onDestroy(cs, 600);
  serverOwner->invoke([&]() { server->close(); }, true);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  serverOwner->invoke([&]() { delete server; }, true);
}

// ============================================================================
// quit() from a foreign thread synchronously tears the pool down.
// ============================================================================
void test_da_quit_from_foreign_thread(DataArrayTcpClient &client) {
  lsNotice() << "=== quit() from foreign thread ===";

  DataArraySocket *socket = client.createSocket();
  g_ledger.onCreate(socket, 700);
  EXPECT_MSG(socket != nullptr, "createSocket failed");
  EXPECT_MSG(client.threads()->size() > 0, "pool has no workers before quit");

  client.destroySocket(socket);
  g_ledger.onDestroy(socket, 700);

  std::thread foreign([&client]() { client.quit(); });
  foreign.join();

  const size_t after = client.threads()->size();
  EXPECT_MSG(after == 0, "threads_=" + std::to_string(after) + " after quit() from foreign thread");
}

// ============================================================================
// ===============  sockets() API probes (DataArrayAbstractTcp)  ==============
// ============================================================================
//
// Each probe creates its own DataArrayTcpClient on `poolOwner` so that
// deferred socketStateChanged / received deliveries land on poolOwner's
// running exec loop. The client is destroyed from poolOwner as well, so
// the destructor drains prior tasks before tearing down the
// FunctionConnector members.

// ----------------------------------------------------------------------------
// Probe A: sockets() returns the number of live sockets.
// ----------------------------------------------------------------------------
void test_sockets_count(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets() count ===";

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() { client = new DataArrayTcpClient("SocketsCountProbe"); }, true);
  if (!client) {
    EXPECT_MSG(false, "client alloc failed");
    return;
  }

  std::vector<DataArraySocket *> sockets;
  for (int i = 0; i < 6; ++i) {
    DataArraySocket *s = client->createSocket();
    if (!s) {
      EXPECT_MSG(false, "createSocket failed");
      break;
    }
    sockets.push_back(s);
  }

  int total = client->sockets();
  lsInfo() << "total:" << total;
  EXPECT(total == 6);

  for (DataArraySocket *s : sockets) client->destroySocket(s);
  poolOwner->invoke([&]() { delete client; }, true);
}

// ----------------------------------------------------------------------------
// Probe B: sockets(lambda) visits each socket exactly once.
// ----------------------------------------------------------------------------
void test_sockets_visitor_visits_all(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets(lambda) visits all ===";

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() { client = new DataArrayTcpClient("SocketsVisitorProbe"); }, true);
  if (!client) {
    EXPECT_MSG(false, "client alloc failed");
    return;
  }

  std::vector<DataArraySocket *> sockets;
  for (int i = 0; i < 5; ++i) {
    DataArraySocket *s = client->createSocket();
    if (!s) break;
    sockets.push_back(s);
  }

  std::atomic<int> visited {0};
  int total = client->sockets([&visited](const DataArraySocket *) { visited.fetch_add(1, std::memory_order_relaxed); });

  lsInfo() << "total:" << total << "visited:" << visited.load();
  EXPECT(total == 5);
  EXPECT(visited.load() == 5);

  for (DataArraySocket *s : sockets) client->destroySocket(s);
  poolOwner->invoke([&]() { delete client; }, true);
}

// ----------------------------------------------------------------------------
// Probe C: visitor runs on the worker thread, not on the caller.
// ----------------------------------------------------------------------------
void test_sockets_visitor_runs_on_worker(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets(lambda) runs on worker ===";

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() { client = new DataArrayTcpClient("SocketsThreadProbe"); }, true);
  if (!client) {
    EXPECT_MSG(false, "client alloc failed");
    return;
  }

  std::vector<DataArraySocket *> sockets;
  for (int i = 0; i < 8; ++i) {
    DataArraySocket *s = client->createSocket();
    if (s) sockets.push_back(s);
  }

  // Collect worker ptr up front. threads() returns a LockData; copy ptr
  // and release the lock before sockets() to avoid holding pool->mutex
  // while sockets() itself locks it.
  std::vector<AbstractThread *> workerPtrs;
  {
    auto locked = client->threads();
    for (AbstractThreadPool::Thread *t : *locked) workerPtrs.push_back(t);
  }

  std::mutex m;
  std::vector<AbstractThread *> observed;

  int total = client->sockets([&m, &observed](const DataArraySocket *) {
    std::lock_guard<std::mutex> l(m);
    observed.push_back(AbstractThread::current());
  });

  bool mismatch = false;
  {
    std::lock_guard<std::mutex> l(m);
    for (AbstractThread *op : observed) {
      bool found = false;
      for (AbstractThread *wp : workerPtrs) {
        if (wp == op) {
          found = true;
          break;
        }
      }
      if (!found) {
        mismatch = true;
        break;
      }
    }
  }

  lsInfo() << "total:" << total << "observed:" << observed.size() << "workers:" << workerPtrs.size() << "mismatch:" << mismatch;
  EXPECT(total == 8);
  EXPECT(observed.size() == 8);
  EXPECT(!mismatch);

  for (DataArraySocket *s : sockets) client->destroySocket(s);
  poolOwner->invoke([&]() { delete client; }, true);
}

// ----------------------------------------------------------------------------
// Probe D: sockets() on an empty pool returns 0; visitor is never invoked.
// ----------------------------------------------------------------------------
void test_sockets_empty_pool(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets() on empty pool ===";

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() { client = new DataArrayTcpClient("SocketsEmptyProbe"); }, true);
  if (!client) {
    EXPECT_MSG(false, "client alloc failed");
    return;
  }

  std::atomic<int> visited {0};
  int total = client->sockets([&visited](const DataArraySocket *) { visited.fetch_add(1); });

  lsInfo() << "total:" << total << "visited:" << visited.load();
  EXPECT(total == 0);
  EXPECT(visited.load() == 0);

  poolOwner->invoke([&]() { delete client; }, true);
}

// ----------------------------------------------------------------------------
// Probe E: sockets() sees the current live set, not a stale snapshot.
// ----------------------------------------------------------------------------
void test_sockets_sees_current_state(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets() sees current state ===";

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() { client = new DataArrayTcpClient("SocketsStateProbe"); }, true);
  if (!client) {
    EXPECT_MSG(false, "client alloc failed");
    return;
  }

  std::vector<DataArraySocket *> sockets;
  for (int i = 0; i < 4; ++i) {
    DataArraySocket *s = client->createSocket();
    if (s) sockets.push_back(s);
  }

  int before = client->sockets();
  EXPECT(before == 4);

  if (!sockets.empty()) {
    client->destroySocket(sockets.back());
    sockets.pop_back();
    // Let the async destroy settle on poolOwner before the next sockets().
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }

  int after = client->sockets();
  lsInfo() << "before:" << before << "after:" << after;
  EXPECT(after == 3);

  for (DataArraySocket *s : sockets) client->destroySocket(s);
  poolOwner->invoke([&]() { delete client; }, true);
}

// ----------------------------------------------------------------------------
// Probe F: sockets() is per-pool, not global.
// ----------------------------------------------------------------------------
void test_sockets_per_pool(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets() is per-pool ===";

  DataArrayTcpClient *a = nullptr;
  DataArrayTcpClient *b = nullptr;
  poolOwner->invoke([&]() {
    a = new DataArrayTcpClient("PoolA");
    b = new DataArrayTcpClient("PoolB");
  }, true);
  if (!a || !b) {
    EXPECT_MSG(false, "client alloc failed");
    return;
  }

  std::vector<DataArraySocket *> aSockets;
  std::vector<DataArraySocket *> bSockets;
  for (int i = 0; i < 3; ++i) {
    DataArraySocket *s = a->createSocket();
    if (s) aSockets.push_back(s);
  }
  for (int i = 0; i < 5; ++i) {
    DataArraySocket *s = b->createSocket();
    if (s) bSockets.push_back(s);
  }

  int ca = a->sockets();
  int cb = b->sockets();
  lsInfo() << "poolA:" << ca << "poolB:" << cb;
  EXPECT(ca == 3);
  EXPECT(cb == 5);

  for (DataArraySocket *s : aSockets) a->destroySocket(s);
  for (DataArraySocket *s : bSockets) b->destroySocket(s);
  poolOwner->invoke([&]() {
    delete a;
    delete b;
  }, true);
}

// ----------------------------------------------------------------------------
// Probe G: sockets() after destroying every socket returns 0.
// Also demonstrates sockets() as a drain barrier: destroySocket is
// asynchronous on the pool owner, so the pool reports non-zero for a
// short while after the last destroySocket call.
// ----------------------------------------------------------------------------
void test_sockets_after_all_destroyed(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets() after all destroyed ===";

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() { client = new DataArrayTcpClient("SocketsDrainProbe"); }, true);
  if (!client) {
    EXPECT_MSG(false, "client alloc failed");
    return;
  }

  std::vector<DataArraySocket *> sockets;
  for (int i = 0; i < 4; ++i) {
    DataArraySocket *s = client->createSocket();
    if (s) sockets.push_back(s);
  }

  EXPECT(client->sockets() == 4);
  for (DataArraySocket *s : sockets) client->destroySocket(s);

  int attempts = 0;
  while (client->sockets() != 0 && attempts++ < 1000) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
  int after = client->sockets();
  lsInfo() << "after drain:" << after << "attempts:" << attempts;
  EXPECT(after == 0);

  poolOwner->invoke([&]() { delete client; }, true);
}

// ----------------------------------------------------------------------------
// Probe H: sockets(lambda) on DataArrayTcpServer — API is symmetric.
// ----------------------------------------------------------------------------
void test_sockets_server_side(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets() on DataArrayTcpServer ===";

  const uint16_t port = 18099;
  DataArrayTcpServer *server = nullptr;
  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() {
    server = new DataArrayTcpServer("SocketsServerProbe");
    client = new DataArrayTcpClient("SocketsServerClient");
  }, true);
  if (!server || !client) {
    EXPECT_MSG(false, "server/client alloc failed");
    if (client) poolOwner->invoke([&]() { delete client; }, true);
    if (server) poolOwner->invoke([&]() { delete server; }, true);
    return;
  }

  // IMPORTANT: every server->sockets() call in this probe is made on
  // poolOwner, the server's owner thread.
  //
  // DataArrayTcpServer::incomingConnection() is delivered by the listener
  // on that owner thread. Under the pool mutex it registers a new worker
  // and increments sockets_count_; after releasing the mutex it starts
  // the worker (when needed), then synchronously creates the accepted
  // socket on that worker.
  //
  // DataArrayAbstractTcp::sockets() dispatches its enumeration to the
  // pool owner, copies the worker list under the pool mutex, then
  // synchronously invokes each worker to inspect that worker's sockets_.
  // Thus this query is ordered with listener callbacks on the owner,
  // while each worker's sockets_ is read on its owning worker.
  std::atomic<bool> listenOk {false};
  poolOwner->invoke([&]() { listenOk = server->listen("127.0.0.1", port); }, true);
  EXPECT_MSG(listenOk.load(), "server.listen(" + std::to_string(port) + ") failed");

  int initial = -1;
  poolOwner->invoke([&]() { initial = server->sockets(); }, true);
  EXPECT(initial == 0);

  if (listenOk.load()) {
    DataArraySocket *cs = client->createSocket();
    if (cs) {
      client->connectToHost(cs, "127.0.0.1", port);

      int attempts = 0;
      int n = 0;
      while (attempts++ < 3000) {
        poolOwner->invoke([&]() { n = server->sockets(); }, true);
        if (n == 1) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      lsInfo() << "server sockets:" << n;
      EXPECT_MSG(n == 1, "server accepted no sockets; n=" + std::to_string(n));

      std::atomic<int> visited {0};
      int visitedCount = 0;
      poolOwner->invoke([&]() { visitedCount = server->sockets([&visited](const DataArraySocket *) { visited.fetch_add(1); }); }, true);
      EXPECT_MSG(visitedCount == 1, "server sockets(lambda) total=" + std::to_string(visitedCount));
      EXPECT_MSG(visited.load() == 1, "server sockets(lambda) visited=" + std::to_string(visited.load()));

      client->destroySocket(cs);
    }
  }

  poolOwner->invoke([&]() { server->close(); }, true);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  poolOwner->invoke([&]() { delete client; }, true);
  poolOwner->invoke([&]() { delete server; }, true);
}
// ----------------------------------------------------------------------------
// Probe I: sockets(lambda) accepts a move-only functor.
//
// The template overload forwards the callable by std::forward into
// Invocable<...>::Function, which constructs F by move. A functor with
// deleted copy ctor and defaulted move ctor must therefore work.
// ----------------------------------------------------------------------------
void test_sockets_move_only_functor(AbstractThread *poolOwner) {
  lsNotice() << "=== sockets(move-only functor) ===";

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() { client = new DataArrayTcpClient("SocketsFunctorProbe"); }, true);
  if (!client) {
    EXPECT_MSG(false, "client alloc failed");
    return;
  }

  std::vector<DataArraySocket *> sockets;
  for (int i = 0; i < 3; ++i) {
    DataArraySocket *s = client->createSocket();
    if (s) sockets.push_back(s);
  }

  std::atomic<int> visited {0};
  int total = client->sockets(CountingFunctor {&visited});

  lsInfo() << "total:" << total << "visited:" << visited.load();
  EXPECT(total == 3);
  EXPECT(visited.load() == 3);

  for (DataArraySocket *s : sockets) client->destroySocket(s);
  poolOwner->invoke([&]() { delete client; }, true);
}

// ============================================================================
// ===============  UAF window: server destroyed with live sockets  ==========
// ============================================================================
//
// Regression test for the UAF that could occur when a server-side socket
// received FIN while DataArrayTcpServer was being destroyed.
//
// The dangerous sequence was:
//
//   worker socket receives FIN
//     -> stateChanged(Unconnected)
//     -> enqueue server()->disconnected(tcpSocket) on the owner thread
//     -> destroy the socket
//     -> possibly schedule destruction of the worker
//
// If the server's members were destroyed before the queued owner-thread
// callback was processed, it could access the already-destroyed
// DataArrayTcpServer::disconnected connector or other server state.
// TSan reported "use of an invalid mutex" or "heap-use-after-free".
//
// The current teardown ordering prevents this:
//
//   - ~DataArrayTcpServer() calls DataArrayTcpServer::quit() in its body,
//     before any DataArrayTcpServer members are destroyed.
//
//   - DataArrayTcpServer::quit() closes the listener, closes all active
//     sockets on their owning worker threads via sockets(), then calls
//     DataArrayAbstractTcp::quit().
//
//   - AbstractThreadPool::quit() synchronously invokes its teardown
//     function on the pool owner thread. Since this test calls quit()
//     from that same thread, AbstractThread::invoke(..., true) executes
//     processTasks() before the teardown function itself. This processes
//     pending owner-thread callbacks, including disconnected() and
//     worker-destruction tasks posted while closing the sockets.
//
//   - The teardown function then stops and deletes any workers still
//     registered in the pool and executes fallback tasks stored in
//     quit_tasks when posting worker destruction to the owner thread
//     was no longer possible.
//
// The important detail is that processTasks() is executed by the
// same-thread synchronous invoke path BEFORE pool teardown, not by an
// additional trailing barrier at the end of AbstractThreadPool::quit().
//
// This test repeatedly creates a server and client, waits until the
// server accepts the connection, destroys the server while the client
// socket is still alive, and immediately closes the client socket.
// It exercises the teardown ordering under repeated FIN/disconnect
// events. Any callback accessing destroyed server state would expose
// the original UAF.
//
// Why it must run on a dedicated owner. Both server and client are
// created on poolOwner, which has its own running exec() loop.
// Server destruction is also explicitly executed on poolOwner,
// exercising the same-thread synchronous invoke path described above.
//
// testMain's event loop is occupied by the outer
// testMain.invoke(..., true) for the entire duration of the test suite.
// Any pool created on testMain binds its thread_ to testMain, so deferred
// connectionStateChanged / received notifications would remain queued
// until the test callback returns. This could leave notifications
// unprocessed until teardown, after the test's FunctionConnectionGuard
// had already been reset. Creating the client on poolOwner ensures that
// its notifications are serviced by a live event loop while the test
// is active.
//
// Why sockets() is invoked via poolOwner.invoke(..., true). This places
// the server's pool-level query on its owner event loop. DataArrayAbstractTcp
// copies the worker list under the pool mutex there, then synchronously
// invokes each worker to inspect its own sockets_. The explicit owner
// invocation keeps the query ordered with listener callbacks and teardown
// tasks; each worker's socket list is inspected on that worker.
//
// Why both server and client must live on poolOwner (NOT on testMain):
// both pools bind their thread_ to the thread on which they are created.
// Using poolOwner ensures that deferred notifications are processed by
// its running exec() loop instead of accumulating on testMain while the
// test suite is executing.
void test_da_server_destroy_uaf_window(AbstractThread *poolOwner) {
  lsNotice() << "=== server destroyed with live socket (UAF window) ===";
  constexpr uint16_t kPort = 18997;
  constexpr int kIterations = 300;

  int foreignTotal = 0;
  int stuck = 0;

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() {
    client = new DataArrayTcpClient("uaf-client-probe");
    client->setReconnectTimeout(0);
  }, true);

  for (int i = 0; i < kIterations; ++i) {
    DataArrayTcpServer *server = nullptr;
    bool listenOk = false;
    poolOwner->invoke([&]() {
      server = new DataArrayTcpServer("uaf-server-probe");
      listenOk = server->listen("127.0.0.1", kPort);
    }, true);
    if (!server || !listenOk) {
      EXPECT_MSG(false, "server listen failed at iter " + std::to_string(i));
      if (server) poolOwner->invoke([&]() { delete server; }, true);
      break;
    }

    DataArraySocket *cs = client->createSocket();
    g_ledger.onCreate(cs, 10000 + i);

    std::atomic<int> foreign {0};
    FunctionConnectionGuard g = client->connectionStateChanged.connect([&, cs](const DataArraySocket *s) {
      if (s != cs) ++foreign;
    });

    client->connectToHost(cs, "127.0.0.1", kPort);

    std::atomic<int> n {0};
    for (int tries = 0; tries < 2000; ++tries) {
      poolOwner->invoke([&]() { n = server->sockets(); }, true);
      if (n.load() > 0) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (n.load() == 0) {
      ++stuck;
      lsError() << "uaf-window iter" << i << ": server did not accept client";
      client->destroySocket(cs);
      g_ledger.onDestroy(cs, 10000 + i);
      g = {};
      poolOwner->invoke([&]() { delete server; }, true);
      continue;
    }

    // Destroy the server while client socket is still live
    poolOwner->invoke([&]() { delete server; }, true);
    server = nullptr;

    // Immediately send FIN from the client
    client->destroySocket(cs);
    g_ledger.onDestroy(cs, 10000 + i);

    // Drain any deferred tasks on poolOwner before next iteration
    poolOwner->invoke([&]() {}, true);

    foreignTotal += foreign.load();
    g = {};
  }

  poolOwner->invoke([&]() { delete client; }, true);

  lsNotice() << "uaf-window summary: iterations=" << kIterations << " stuck=" << stuck << " foreign=" << foreignTotal;
  EXPECT_MSG(stuck == 0, "server never accepted in " + std::to_string(stuck) + "/" + std::to_string(kIterations) + " iterations");
  EXPECT_MSG(foreignTotal == 0, "foreign connectionStateChanged deliveries: " + std::to_string(foreignTotal));
}

// ============================================================================
// ===============  Concurrent worker churn & findMinimalSocketsThread  =======
// ============================================================================
//
// Exercises concurrent connect/close cycles with maxThreads = 2 while thread 1
// holds an anchor socket and thread 2 is repeatedly spawned and reaped as its
// sole socket connects and closes. Catches:
//   - double destroy() / UAF on worker Thread when sockets_count_ hits 0
//   - findMinimalSocketsThread() / removeThread() races under pool->mutex
//   - stale socket->thread_ / disconnected delivery races during worker churn
void test_da_concurrent_worker_churn(AbstractThread *poolOwner) {
  lsNotice() << "=== concurrent worker churn (findMinimalSocketsThread / destroy) ===";
  constexpr uint16_t kPort = 18998;
  constexpr int kIterations = 300;

  DataArrayTcpServer *server = nullptr;
  bool listenOk = false;
  poolOwner->invoke([&]() {
    server = new DataArrayTcpServer("ChurnServer");
    server->init(30000, 0, 10000, 2, 64);
    listenOk = server->listen("127.0.0.1", kPort);
  }, true);
  EXPECT_MSG(server && listenOk, "ChurnServer listen failed");
  if (!server || !listenOk) {
    if (server) poolOwner->invoke([&]() { delete server; }, true);
    return;
  }

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() {
    client = new DataArrayTcpClient("ChurnClient");
    client->init(30000, 0, 10000, 4, 64);
    client->setReconnectTimeout(0);
  }, true);
  EXPECT_MSG(client != nullptr, "ChurnClient alloc failed");
  if (!client) {
    poolOwner->invoke([&]() { delete server; }, true);
    return;
  }

  // Anchor socket occupies worker 1 on the server so threads_.size() >= 1
  DataArraySocket *anchor = client->createSocket();
  EXPECT_MSG(anchor != nullptr, "anchor createSocket failed");
  std::atomic<bool> anchorActive {false};
  FunctionConnectionGuard anchorGuard;
  poolOwner->invoke([&]() {
    anchorGuard = client->connectionStateChanged.connect([&](const DataArraySocket *s) {
      if (s == anchor && s->state() == AbstractSocket::State::Active) anchorActive.store(true);
    });
  }, true);
  client->connectToHost(anchor, "127.0.0.1", kPort);
  EXPECT_MSG(wait_for([&] { return anchorActive.load(); }, 2000), "anchor socket did not reach Active");

  std::atomic<bool> stop {false};
  std::atomic<int> completed {0};

  std::thread racer([&]() {
    while (!stop.load(std::memory_order_relaxed)) {
      DataArraySocket *s = client->createSocket();
      if (!s) continue;
      client->connectToHost(s, "127.0.0.1", kPort);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      client->destroySocket(s);
    }
  });

  for (int i = 0; i < kIterations; ++i) {
    DataArraySocket *s = client->createSocket();
    if (s) {
      client->connectToHost(s, "127.0.0.1", kPort);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      client->destroySocket(s);
    }
    completed.fetch_add(1, std::memory_order_relaxed);
  }

  stop.store(true, std::memory_order_relaxed);
  racer.join();

  poolOwner->invoke([&]() { anchorGuard = {}; }, true);
  client->destroySocket(anchor);

  EXPECT_MSG(wait_for([&] { return client->sockets() == 0; }, 2000), "client sockets did not drain");
  EXPECT_MSG(wait_for(
                 [&] {
    int n = -1;
    poolOwner->invoke([&]() { n = server->sockets(); }, true);
    return n == 0;
  }, 2000),
             "server sockets did not drain");

  poolOwner->invoke([&]() {
    delete client;
    delete server;
  }, true);

  EXPECT(completed.load() == kIterations);
}

// ============================================================================
// MockDnsServer — UDP+TCP DNS responder for AddressResolver regression tests.
//
// Config.udp_tc = true  → UDP query answered with TC=1 (truncated)
// Config.tcp_answer     → TCP query answered with A-record (192.0.2.1)
//
// The UDP TC=1 → TCP retry is the canonical trigger for the multi-socket
// path in AddressResolver: c-ares opens a second socket (TCP) while the
// first (UDP) is still tracked, exactly the sequence that broke
// Private::events when it was a scalar.
// ============================================================================
class MockDnsServer {
public:
  struct Config {
    bool udp_tc = false;
    bool tcp_answer = true;
    uint8_t answer_ip[4] = {192, 0, 2, 1};  // TEST-NET-1
  };

  MockDnsServer() = default;
  ~MockDnsServer() { stop(); }
  MockDnsServer(const MockDnsServer &) = delete;
  MockDnsServer &operator=(const MockDnsServer &) = delete;

  bool start(uint16_t port, Config cfg) {
    stop();
    cfg_ = cfg;

    sockaddr_in sa {};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    udp_fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (udp_fd_ < 0) return false;
    if (::bind(udp_fd_, (sockaddr *)&sa, sizeof(sa)) < 0) {
      stop();
      return false;
    }

    tcp_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (tcp_fd_ < 0) {
      stop();
      return false;
    }
    int one = 1;
    ::setsockopt(tcp_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (::bind(tcp_fd_, (sockaddr *)&sa, sizeof(sa)) < 0) {
      stop();
      return false;
    }
    if (::listen(tcp_fd_, 8) < 0) {
      stop();
      return false;
    }

    udp_notifier_ = std::make_unique<AsyncFw::PollNotifier>(udp_fd_);
    udp_notifier_->notify.connect([this](AsyncFw::AbstractThread::PollEvents) { handleUdp(); });
    tcp_notifier_ = std::make_unique<AsyncFw::PollNotifier>(tcp_fd_);
    tcp_notifier_->notify.connect([this](AsyncFw::AbstractThread::PollEvents) { handleTcp(); });

    return !udp_notifier_->fail() && !tcp_notifier_->fail();
  }

  void stop() {
  #ifdef IO_URING_ASYNC_CANCEL
    bool hadFds = udp_fd_ >= 0 || tcp_fd_ >= 0;
  #endif
    udp_notifier_.reset();
    tcp_notifier_.reset();
    if (udp_fd_ >= 0) {
      ::close(udp_fd_);
      udp_fd_ = -1;
    }
    if (tcp_fd_ >= 0) {
      ::close(tcp_fd_);
      tcp_fd_ = -1;
    }
  #ifdef IO_URING_ASYNC_CANCEL
    // With IO_URING_ASYNC_CANCEL, removePollDescriptor() queues an asynchronous
    // io_uring_prep_cancel; spin the event loop briefly so the kernel submits
    // and completes the cancellation and releases the port before the next bind().
    if (hadFds) {
      lsWarning() << LogStream::Color::Red << "ENABLED IO_URING_ASYNC_CANCEL";
      AbstractThread::Waiter waiter;
      AbstractThread::current()->invoke([&waiter]() { waiter.complete(); });
      waiter.wait();
    }
  #endif
  }

private:
  void handleUdp() {
    uint8_t buf[512];
    sockaddr_in from {};
    socklen_t flen = sizeof(from);
    ssize_t n = ::recvfrom(udp_fd_, buf, sizeof(buf), 0, (sockaddr *)&from, &flen);
    if (n < 12) return;
    std::vector<uint8_t> resp;
    if (cfg_.udp_tc) buildTruncated(buf, n, resp);
    else buildAnswer(buf, n, resp);
    ::sendto(udp_fd_, resp.data(), resp.size(), 0, (sockaddr *)&from, flen);
  }

  void handleTcp() {
    int fd = ::accept(tcp_fd_, nullptr, nullptr);
    if (fd < 0) return;
    struct timeval tv {1, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    uint8_t len_buf[2];
    if (::read(fd, len_buf, 2) != 2) {
      ::close(fd);
      return;
    }
    uint16_t qlen = (len_buf[0] << 8) | len_buf[1];
    std::vector<uint8_t> query(qlen);
    size_t got = 0;
    while (got < qlen) {
      ssize_t r = ::read(fd, query.data() + got, qlen - got);
      if (r <= 0) {
        ::close(fd);
        return;
      }
      got += r;
    }

    std::vector<uint8_t> resp;
    if (cfg_.tcp_answer) buildAnswer(query.data(), qlen, resp);
    else buildNxDomain(query.data(), qlen, resp);

    uint8_t out_len[2] = {static_cast<uint8_t>(resp.size() >> 8), static_cast<uint8_t>(resp.size() & 0xff)};
    (void)!::write(fd, out_len, 2);
    (void)!::write(fd, resp.data(), resp.size());
    ::close(fd);
  }

  static size_t questionEnd(const uint8_t *query, size_t qlen) {
    if (qlen < 12) return 0;
    uint16_t qdcount = (query[4] << 8) | query[5];
    size_t pos = 12;
    for (uint16_t q = 0; q < qdcount; ++q) {
      while (pos < qlen && query[pos] != 0) {
        uint8_t len = query[pos];
        if (pos + 1 + len > qlen) return 0;
        pos += 1 + len;
      }
      if (pos >= qlen) return 0;
      ++pos;  // root label (0x00)
      if (pos + 4 > qlen) return 0;
      pos += 4;  // QTYPE (2) + QCLASS (2)
    }
    return pos;
  }

  void buildAnswer(const uint8_t *query, size_t qlen, std::vector<uint8_t> &out) const {
    const size_t qend = questionEnd(query, qlen);
    if (qend == 0) return;

    out.resize(12);
    out[0] = query[0];
    out[1] = query[1];  // ID
    out[2] = 0x81;      // QR=1, RD=1
    out[3] = 0x80;      // RA=1, RCODE=0
    out[4] = 0;
    out[5] = 1;  // QDCOUNT=1
    out[6] = 0;
    out[7] = 1;  // ANCOUNT=1
    out[8] = 0;
    out[9] = 0;
    out[10] = 0;
    out[11] = 0;  // NS/AR = 0

    out.insert(out.end(), query + 12, query + qend);

    out.push_back(0xC0);
    out.push_back(0x0C);  // NAME: pointer to QNAME
    out.push_back(0x00);
    out.push_back(0x01);  // TYPE=A
    out.push_back(0x00);
    out.push_back(0x01);  // CLASS=IN
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x00);
    out.push_back(0x3C);  // TTL=60
    out.push_back(0x00);
    out.push_back(0x04);  // RDLENGTH=4
    out.insert(out.end(), cfg_.answer_ip, cfg_.answer_ip + 4);
  }

  void buildTruncated(const uint8_t *query, size_t qlen, std::vector<uint8_t> &out) const {
    const size_t qend = questionEnd(query, qlen);
    if (qend == 0) return;

    out.resize(12);
    out[0] = query[0];
    out[1] = query[1];
    out[2] = 0x83;  // QR=1, TC=1, RD=1
    out[3] = 0x80;  // RA=1, RCODE=0
    out[4] = 0;
    out[5] = 1;  // QDCOUNT=1
    out[6] = 0;
    out[7] = 0;  // ANCOUNT=0
    out[8] = 0;
    out[9] = 0;
    out[10] = 0;
    out[11] = 0;
    out.insert(out.end(), query + 12, query + qend);  // question only
  }

  void buildNxDomain(const uint8_t *query, size_t qlen, std::vector<uint8_t> &out) const {
    const size_t qend = questionEnd(query, qlen);
    if (qend == 0) return;

    out.resize(12);
    out[0] = query[0];
    out[1] = query[1];
    out[2] = 0x81;  // QR=1, RD=1
    out[3] = 0x83;  // RA=1, RCODE=3 (NXDOMAIN)
    out[4] = 0;
    out[5] = 1;  // QDCOUNT=1
    out[6] = 0;
    out[7] = 0;
    out[8] = 0;
    out[9] = 0;
    out[10] = 0;
    out[11] = 0;
    out.insert(out.end(), query + 12, query + qend);
  }

  Config cfg_;
  int udp_fd_ = -1;
  int tcp_fd_ = -1;
  std::unique_ptr<AsyncFw::PollNotifier> udp_notifier_;
  std::unique_ptr<AsyncFw::PollNotifier> tcp_notifier_;
};

struct ResolveOutcome {
  int status = -1;
  int64_t ms = 0;
  std::vector<std::string> addrs;
};

// Runs one resolve using a fresh AddressResolver, blocking via nested exec
// on the current thread. Both the mock DNS PollNotifiers and the resolver's
// c-ares poll tasks are driven by that nested exec.
ResolveOutcome runResolve(const std::vector<std::string> &servers, const std::string &host, AsyncFw::AddressResolver::Family family, int timeoutMs) {
  using namespace AsyncFw;
  ResolveOutcome r;
  AbstractThread::Waiter waiter;
  AddressResolver resolver(servers);
  FunctionConnectionGuard g = resolver.completed.connect([&r, &waiter](int status, const std::vector<std::string> &addrs) {
    r.status = status;
    r.addrs = addrs;
    waiter.complete();
  });

  // Safety net: if resolve somehow never calls completed, force exit.
  int capId = AbstractThread::current()->appendTimerTask(timeoutMs + 1000, [&waiter]() { waiter.complete(); });

  auto t0 = std::chrono::steady_clock::now();
  resolver.resolve(host, family, timeoutMs);
  waiter.wait();
  r.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  AbstractThread::current()->removeTimer(capId);
  return r;
}

// ============================================================================
// Group K. AddressResolver — mock DNS on 127.0.0.1:10053
// ============================================================================

// Baseline: single UDP socket, no TC flag. Must pass before and after the
// multi-socket fix; guards against regressions in the simple path.
void test_address_resolver_single_socket() {
  lsNotice() << "=== AddressResolver single UDP socket ===";
  MockDnsServer dns;
  EXPECT_MSG(dns.start(10053, {.udp_tc = false, .tcp_answer = true}), "mock DNS bind on 127.0.0.1:10053 failed (port busy?)");

  ResolveOutcome r = runResolve({"127.0.0.1:10053"}, "single.example", AsyncFw::AddressResolver::Inet, 2000);

  EXPECT_MSG(r.status == ARES_SUCCESS, "single-socket status=" + std::to_string(r.status) + " (" + ares_strerror(r.status) + ")");
  EXPECT_MSG(r.addrs.size() == 1 && r.addrs[0] == "192.0.2.1", "single-socket addrs mismatch (expected 192.0.2.1)");
  EXPECT_MSG(r.ms < 1000, "single-socket took " + std::to_string(r.ms) + "ms");
}

// Regression: UDP TC=1 forces c-ares to fall back to TCP. The new TCP
// socket is opened while the UDP socket is still tracked — this is the
// exact sequence that broke Private::events when it was a scalar. Fixed:
// resolve completes in < 100ms with a real address. Broken: 2000ms timeout
// (ARES_ECANCELLED) because the TCP socket never enters poll.
void test_address_resolver_tcp_fallback() {
  lsNotice() << "=== AddressResolver UDP TC=1 -> TCP fallback ===";
  MockDnsServer dns;
  EXPECT_MSG(dns.start(10053, {.udp_tc = true, .tcp_answer = true}), "mock DNS bind on 127.0.0.1:10053 failed");

  ResolveOutcome r = runResolve({"127.0.0.1:10053"}, "fallback.example", AsyncFw::AddressResolver::Inet, 2000);

  EXPECT_MSG(r.status == ARES_SUCCESS, "TCP fallback status=" + std::to_string(r.status) + " (" + ares_strerror(r.status) + ") — multi-socket bug regressed");
  EXPECT_MSG(r.addrs.size() == 1 && r.addrs[0] == "192.0.2.1", "TCP fallback addrs mismatch (expected 192.0.2.1)");
  EXPECT_MSG(r.ms < 1000, "TCP fallback took " + std::to_string(r.ms) + "ms — TCP socket not polled (Private::events bug)");
}

// Stress: N consecutive TCP-fallback resolves. Each iteration creates a
// fresh AddressResolver + ~Private; the ~AddressResolver cleanup must not
// leave orphan poll tasks in AbstractThread::poll_tasks (the "poll task
// list not empty" symptom). If a regression reintroduces the orphan-
// append bug, the framework's own ~AbstractThread will log it — and the
// test framework treats any ~AbstractThread warning as a soft signal
// captured in the test output.
void test_address_resolver_tcp_fallback_iterations() {
  lsNotice() << "=== AddressResolver TCP fallback stress iterations ===";
  constexpr int kIter = 5;
  MockDnsServer dns;
  EXPECT_MSG(dns.start(10053, {.udp_tc = true, .tcp_answer = true}), "mock DNS bind on 127.0.0.1:10053 failed");

  int failures = 0;
  int64_t maxMs = 0;
  for (int i = 0; i < kIter; ++i) {
    ResolveOutcome r = runResolve({"127.0.0.1:10053"}, "iter" + std::to_string(i) + ".example", AsyncFw::AddressResolver::Inet, 2000);
    if (r.status != ARES_SUCCESS) {
      ++failures;
      lsError() << "iteration" << i << "status=" << r.status << ares_strerror(r.status);
    }
    if (r.ms > maxMs) maxMs = r.ms;
  }

  EXPECT_MSG(failures == 0, std::to_string(failures) + "/" + std::to_string(kIter) + " TCP-fallback iterations failed");
  EXPECT_MSG(maxMs < 1000, "max iteration took " + std::to_string(maxMs) + "ms");
}

// ============================================================================
// HttpServer TLS handshake failure — readTimeout timer must not outlive socket
// ============================================================================
//
// Regression for HttpSocket::activateEvent() UAF:
//   1. Client connects to TLS-enabled HttpServer and sends non-TLS bytes
//      (or closes during handshake).
//   2. AbstractTlsSocket::activateEvent() fails SSL_accept(), calls close(),
//      which transitions HttpServer::TcpSocket to Unconnected -> destroy().
//   3. Without the fix, HttpSocket::activateEvent() still armed the
//      readTimeout timer after AbstractTlsSocket::activateEvent() returned,
//      and destroy() cleared AbstractSocket::thread_ before ~HttpSocket(),
//      leaving the timer active on a freed TcpSocket -> SIGSEGV / ASan UAF
//      when readTimeout fires.
void test_https_handshake_fail_timer_uaf(AbstractThread *poolOwner) {
  lsNotice() << "=== HttpServer TLS handshake failure timer UAF ===";

  TlsContext srvTls;
  EXPECT_MSG(srvTls.generateKey("prime256v1"), "generateKey failed");
  EXPECT_MSG(srvTls.generateCertificate({{"CN", "localhost"}}, "DNS:localhost,IP:127.0.0.1"), "generateCertificate failed");
  srvTls.setVerifyPeer(false);

  HttpServer *server = nullptr;
  uint16_t port = 0;

  poolOwner->invoke([&]() {
    server = new HttpServer;
    server->setTlsContext(srvTls);
    server->setIdleTimeout(50);  // short timeout so the regression triggers quickly
    if (server->listen(0)) port = server->port();
  }, true);

  EXPECT_MSG(server != nullptr && port > 0, "HttpServer TLS listen failed");
  if (!server || port == 0) {
    if (server) poolOwner->invoke([&]() { delete server; }, true);
    return;
  }

  // 1. Plain TCP client sends invalid (non-TLS) data -> SSL_accept fails -> TcpSocket destroyed
  int fd1 = ::socket(AF_INET, SOCK_STREAM, 0);
  EXPECT(fd1 >= 0);
  if (fd1 >= 0) {
    sockaddr_in sa {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(port);
    if (::connect(fd1, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)) == 0) {
      const char garbage[] = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
      (void)!::write(fd1, garbage, sizeof(garbage) - 1);
    }
    ::close(fd1);
  }

  // 2. Plain TCP client connects and immediately closes without sending ClientHello
  int fd2 = ::socket(AF_INET, SOCK_STREAM, 0);
  EXPECT(fd2 >= 0);
  if (fd2 >= 0) {
    sockaddr_in sa {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(port);
    (void)::connect(fd2, reinterpret_cast<sockaddr *>(&sa), sizeof(sa));
    ::close(fd2);
  }

  // Wait longer than readTimeout (50ms) while poolOwner's event loop ticks.
  // Before the fix, the orphaned timer fires here on the destroyed TcpSocket.
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  poolOwner->invoke([]() {}, true);

  poolOwner->invoke([&]() {
    server->close();
    delete server;
  }, true);

  EXPECT(true);
}

// ============================================================================
// HttpServer HTTP/1.0 file transfer with small-window uIP-like client
// ============================================================================
//
// Reproduces the exact wget_uip client scenario (UIP_CONF_BUFFER_SIZE = 420 ->
// UIP_RECEIVE_WINDOW = 366 bytes, HTTP/1.0):
//   1. Client sends an HTTP/1.0 GET request for a ~64 KiB file (> 16 KiB
//      SOCKET_WRITE_SIZE) and advertises a tiny TCP receive window.
//   2. Server sends headers + file in chunks; the kernel send buffer fills up
//      and the remainder is queued in AbstractSocket's write buffer (wda)
//      before HttpSocket calls disconnect() (HTTP/1.0 -> connectionClose = true).
//   3. disconnect() transitions the socket to State::Closing without closing
//      the fd prematurely, letting PollOut drain wda completely into the
//      kernel send buffer before issuing shutdown(SHUT_RDWR).
void test_http_uip_file_download(AbstractThread *poolOwner) {
  lsNotice() << "=== HttpServer HTTP/1.0 uIP small-window file download ===";

  const std::string dir = "/tmp/AsyncFw-test-http-uip";
  const std::string filePath = dir + "/payload.bin";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);

  // 64 KiB payload (> 16 KiB SOCKET_WRITE_SIZE) with deterministic pattern
  constexpr std::size_t kPayloadSize = 64 * 1024;
  std::string expectedPayload(kPayloadSize, '\0');
  for (std::size_t i = 0; i < kPayloadSize; ++i) { expectedPayload[i] = static_cast<char>((i * 131 + 17) & 0xFF); }
  {
    std::ofstream out(filePath, std::ios::binary);
    out.write(expectedPayload.data(), expectedPayload.size());
  }

  HttpServer *server = nullptr;
  uint16_t port = 0;

  poolOwner->invoke([&]() {
    server = new HttpServer(dir);
    if (server->listen(0)) port = server->port();
  }, true);

  EXPECT_MSG(server != nullptr && port > 0, "HttpServer listen failed");
  if (!server || port == 0) {
    if (server) poolOwner->invoke([&]() { delete server; }, true);
    std::filesystem::remove_all(dir, ec);
    return;
  }

  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  EXPECT_MSG(fd >= 0, "client socket() failed");
  if (fd >= 0) {
    // Advertise a tiny receive window mimicking uIP (UIP_RECEIVE_WINDOW = 366)
    int rcvbuf = 1024;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    struct timeval tv {5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    sockaddr_in sa {};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(port);

    int rc = ::connect(fd, reinterpret_cast<sockaddr *>(&sa), sizeof(sa));
    EXPECT_MSG(rc == 0, "connect() to HttpServer failed");

    if (rc == 0) {
      const std::string req =
          "GET /payload.bin HTTP/1.0\r\n"
          "Host: 127.0.0.1\r\n"
          "User-Agent: uIP/1.0\r\n\r\n";
      ssize_t sent = ::write(fd, req.data(), req.size());
      EXPECT_MSG(sent == static_cast<ssize_t>(req.size()), "write() request failed");

      // Give the server time to read the file into the kernel send buffer and
      // call disconnect() -> shutdown(SHUT_WR) while the client has not yet
      // drained the window.
      std::this_thread::sleep_for(std::chrono::milliseconds(30));

      constexpr std::size_t kUipWindow = 366;
      char buf[kUipWindow];
      std::string rawResponse;
      rawResponse.reserve(kPayloadSize + 512);

      bool gotCleanEof = false;
      bool gotReadError = false;
      for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
          rawResponse.append(buf, static_cast<std::size_t>(n));
          // Pace reads to emulate uIP stop-and-wait poll loop
          std::this_thread::sleep_for(std::chrono::microseconds(200));
        } else if (n == 0) {
          gotCleanEof = true;
          break;
        } else {
          gotReadError = true;
          lsError() << "uIP recv() error errno=" << errno;
          break;
        }
      }

      EXPECT_MSG(gotCleanEof && !gotReadError, "expected clean FIN (EOF) after full file transfer, gotReadError=" + std::to_string(gotReadError));

      std::size_t hdrEnd = rawResponse.find("\r\n\r\n");
      EXPECT_MSG(hdrEnd != std::string::npos, "HTTP header terminator not found");
      if (hdrEnd != std::string::npos) {
        std::string header = rawResponse.substr(0, hdrEnd);
        std::string body = rawResponse.substr(hdrEnd + 4);
        EXPECT_MSG(header.find("HTTP/1.0 200") != std::string::npos, "unexpected status line in header: " + header);
        EXPECT_MSG(header.find("Content-Length: " + std::to_string(kPayloadSize)) != std::string::npos, "missing/wrong Content-Length in header: " + header);
        EXPECT_MSG(body.size() == kPayloadSize, "downloaded size mismatch: got " + std::to_string(body.size()) + ", expected " + std::to_string(kPayloadSize));
        EXPECT_MSG(body == expectedPayload, "downloaded payload content corrupted");
      }
    }
    ::close(fd);
  }

  // Let poolOwner process the client's FIN and destroy the server TcpSocket
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  poolOwner->invoke([&]() {
    server->close();
    delete server;
  }, true);

  std::filesystem::remove_all(dir, ec);
}

#endif  // !_WIN32

// ============================================================================
// Group T. Timer::Single & Timer::SingleGuard
// ============================================================================
void test_timer_single_and_guard() {
  lsNotice() << "=== Timer::Single & Timer::SingleGuard ===";

  Thread t("timer-single-test");
  t.start();

  std::atomic<int> firedFireAndForget {0};
  std::atomic<int> firedCancelled {0};
  std::atomic<int> firedGuardScope {0};
  std::atomic<int> firedGuardReassignedOld {0};
  std::atomic<int> firedGuardReassignedNew {0};
  std::atomic<int> firedDirectInitGuard {0};
  std::atomic<bool> done {false};

  t.invoke([&]() {
    AbstractThread::Waiter waiter;

    // 1. Fire-and-forget: временный Single не отменяется при разрушении
    Timer::single(10, [&]() { ++firedFireAndForget; });

    // 2. Явная отмена через cancel()
    auto st1 = Timer::single(20, [&]() { ++firedCancelled; });
    EXPECT(static_cast<bool>(st1));
    st1.cancel();
    EXPECT(!static_cast<bool>(st1));
    st1.cancel();  // повторный вызов безопасен

    // 3. Автоматическая отмена при выходе за скоуп (SingleGuard)
    {
      Timer::SingleGuard st2;
      st2 = Timer::single(30, [&]() { ++firedGuardScope; });
      EXPECT(static_cast<bool>(st2));
    }

    // 4. Перезапуск / переприсваивание (старый отменяется, срабатывает только новый)
    Timer::SingleGuard st3;
    st3 = Timer::single(40, [&]() { ++firedGuardReassignedOld; });
    st3 = Timer::single(50, [&]() {
      ++firedGuardReassignedNew;
      waiter.complete();
    });

    // 5. Прямая инициализация SingleGuard
    {
      Timer::SingleGuard st4 = Timer::single(25, [&]() { ++firedDirectInitGuard; });
    }

    waiter.wait();
    // После срабатывания st3 должен автоматически сброситься в false
    EXPECT(!static_cast<bool>(st3));
    done = true;
  }, true);

  // 6. SingleGuard переживает завершение потока (removeTimer выполняется синхронно)
  std::atomic<bool> firedAfterQuit {false};
  {
    Thread t2("timer-single-after-quit");
    t2.start();
    Timer::SingleGuard stAfterQuit;
    t2.invoke([&]() { stAfterQuit = Timer::single(60000, [&]() { firedAfterQuit = true; }); }, true);
    t2.quit();
    t2.waitFinished();
    // ~stAfterQuit сработает здесь, когда t2 уже в состоянии Finished
  }

  EXPECT_MSG(!firedAfterQuit.load(), "SingleGuard destroyed after thread finished must not fire or crash");
  EXPECT(done.load());
  EXPECT_MSG(firedFireAndForget.load() == 1, "fire-and-forget timer must fire once");
  EXPECT_MSG(firedCancelled.load() == 0, "explicitly cancelled Single must not fire");
  EXPECT_MSG(firedGuardScope.load() == 0, "SingleGuard must cancel timer on scope exit");
  EXPECT_MSG(firedGuardReassignedOld.load() == 0, "reassigned SingleGuard must cancel previous timer");
  EXPECT_MSG(firedGuardReassignedNew.load() == 1, "reassigned SingleGuard must fire new timer");
  EXPECT_MSG(firedDirectInitGuard.load() == 0, "direct-initialized SingleGuard must cancel on scope exit");

  // 7. Lvalue & rvalue functor copy/move counts and lifetime safety
  {
    struct CaptureProbe {
      std::atomic<int> *copies;
      std::atomic<int> *moves;
      int val = 0;

      CaptureProbe(std::atomic<int> *c, std::atomic<int> *m, int v) : copies(c), moves(m), val(v) {}
      CaptureProbe(const CaptureProbe &o) : copies(o.copies), moves(o.moves), val(o.val) { copies->fetch_add(1, std::memory_order_relaxed); }
      CaptureProbe(CaptureProbe &&o) noexcept : copies(o.copies), moves(o.moves), val(o.val) {
        o.val = -1;
        moves->fetch_add(1, std::memory_order_relaxed);
      }
      CaptureProbe &operator=(const CaptureProbe &) = delete;
      CaptureProbe &operator=(CaptureProbe &&) = delete;
    };

    std::atomic<int> copies {0};
    std::atomic<int> moves {0};
    std::atomic<int> lvalObserved {0};
    std::atomic<int> rvalObserved {0};

    t.invoke([&]() {
      AbstractThread::Waiter waiter;

      // 7a. Lvalue lambda destroyed immediately after Timer::single() returns
      copies.store(0, std::memory_order_relaxed);
      moves.store(0, std::memory_order_relaxed);
      {
        auto lvalFn = [cap = CaptureProbe {&copies, &moves, 123}, &lvalObserved]() { lvalObserved.store(cap.val, std::memory_order_relaxed); };
        Timer::single(15, lvalFn);
      }  // lvalFn and its local CaptureProbe are destroyed here, before timer fires
      EXPECT_MSG(copies.load(std::memory_order_relaxed) == 1, "Timer::single(lvalue) copies=" + std::to_string(copies.load()) + " (expected 1)");
      EXPECT_MSG(moves.load(std::memory_order_relaxed) == 0, "Timer::single(lvalue) moves=" + std::to_string(moves.load()) + " (expected 0)");

      // 7b. Rvalue lambda: 0 copies, 1 move
      copies.store(0, std::memory_order_relaxed);
      moves.store(0, std::memory_order_relaxed);
      Timer::single(25, [cap = CaptureProbe {&copies, &moves, 456}, &rvalObserved, &waiter]() {
        rvalObserved.store(cap.val, std::memory_order_relaxed);
        waiter.complete();
      });
      EXPECT_MSG(copies.load(std::memory_order_relaxed) == 0, "Timer::single(rvalue) copies=" + std::to_string(copies.load()) + " (expected 0)");
      EXPECT_MSG(moves.load(std::memory_order_relaxed) == 1, "Timer::single(rvalue) moves=" + std::to_string(moves.load()) + " (expected 1)");

      waiter.wait();
    }, true);

    EXPECT_MSG(lvalObserved.load(std::memory_order_relaxed) == 123, "Timer::single(lvalue) observed corrupted value: " + std::to_string(lvalObserved.load()));
    EXPECT_MSG(rvalObserved.load(std::memory_order_relaxed) == 456, "Timer::single(rvalue) observed corrupted value: " + std::to_string(rvalObserved.load()));
  }
}

// ============================================================================
// Worker re-attachment when pool owner stops mid-destroySocket()
// ============================================================================
//
// Reproduces the race window in DataArrayTcpClient::destroySocket():
//   1. Caller checks `thread_->running()` (true) and calls `removeThread(thread)`.
//   2. Caller blocks on `thread->invoke(..., true)` to destroy the socket.
//   3. Before `thread->destroy()` posts the delete-task to `pool->thread_`,
//      the pool owner quits and transitions to Finished.
//   4. `pool->thread_->invoke(...)` inside `AbstractThreadPool::Thread::destroy()`
//      returns false and re-attaches the worker via `pool->appendThread(this)`
//      so `~DataArrayTcpClient()` / `~AbstractThreadPool::quit()` stops and deletes
//      it cleanly instead of leaking it into static teardown.
void test_da_destroy_socket_owner_quit_race() {
  lsNotice() << "=== destroySocket() vs pool owner quit() race window ===";
  constexpr int kIterations = 25;

  size_t baselineThreads = 0;
  {
    auto locked = AbstractThread::threads();
    baselineThreads = locked->size();
  }

  for (int i = 0; i < kIterations; ++i) {
    Thread poolOwner("RacePoolOwner");
    poolOwner.start();

    DataArrayTcpClient *client = nullptr;
    poolOwner.invoke([&client]() {
      client = new DataArrayTcpClient("RaceClient");
      client->setReconnectTimeout(0);
    }, true);
    EXPECT_MSG(client != nullptr, "client alloc failed at iter " + std::to_string(i));
    if (!client) {
      poolOwner.quit();
      poolOwner.waitFinished();
      break;
    }

    DataArraySocket *socket = client->createSocket();
    EXPECT_MSG(socket != nullptr, "createSocket failed at iter " + std::to_string(i));
    AbstractThread *worker = socket->thread();

    std::atomic<bool> workerBusy {false};
    std::atomic<bool> destroyEntered {false};

    // Hold the worker briefly so `destroySocket()` pauses at `thread->invoke(..., true)`
    // after `removeThread(thread)` and before `thread->destroy()`.
    worker->invoke([&workerBusy, &destroyEntered]() {
      workerBusy.store(true, std::memory_order_release);
      while (!destroyEntered.load(std::memory_order_acquire)) { std::this_thread::yield(); }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    });

    while (!workerBusy.load(std::memory_order_acquire)) { std::this_thread::yield(); }

    std::thread destroyer([client, socket, &destroyEntered]() {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
      destroyEntered.store(true, std::memory_order_release);
      client->destroySocket(socket);
    });

    while (!destroyEntered.load(std::memory_order_acquire)) { std::this_thread::yield(); }
    std::this_thread::sleep_for(std::chrono::microseconds(500));
    poolOwner.quit();
    poolOwner.waitFinished();

    destroyer.join();

    // Owner event loop is already Finished; delete client directly so
    // `~AbstractThreadPool::quit()` stops and deletes the re-attached worker.
    delete client;
  }

  size_t finalThreads = 0;
  {
    auto locked = AbstractThread::threads();
    finalThreads = locked->size();
  }
  EXPECT_MSG(finalThreads == baselineThreads, "orphaned threads left in AbstractThread::threads(): before=" + std::to_string(baselineThreads) + " after=" + std::to_string(finalThreads));
}

// ============================================================================
// RrdServer + RrdClient synchronization & lag-reset recovery
// ============================================================================
void test_rrd_client_server_sync(AbstractThread *poolOwner) {
  lsNotice() << "=== RrdServer + RrdClient sync & lag recovery ===";

  constexpr int kDbSize = 10;
  constexpr uint16_t kPort = 18996;

  Rrd serverRrd0(kDbSize);
  Rrd serverRrd1(kDbSize);
  for (int i = 1; i <= 5; ++i) {
    serverRrd0.append(DataArray("s0-" + std::to_string(i)));
    serverRrd1.append(DataArray("s1-" + std::to_string(i)));
  }

  DataArrayTcpServer *tcpServer = nullptr;
  RrdServer *rrdServer = nullptr;
  bool listenOk = false;

  poolOwner->invoke([&]() {
    tcpServer = new DataArrayTcpServer("RrdTestServer");
    rrdServer = new RrdServer(tcpServer, {&serverRrd0, &serverRrd1});
    listenOk = tcpServer->listen("127.0.0.1", kPort);
  }, true);

  EXPECT_MSG(listenOk, "RrdTestServer listen failed");
  if (!listenOk) {
    poolOwner->invoke([&]() {
      delete rrdServer;
      delete tcpServer;
    }, true);
    return;
  }

  Rrd clientRrd0(kDbSize);
  Rrd clientRrd1(kDbSize);

  DataArrayTcpClient *tcpClient = nullptr;
  DataArraySocket *clientSocket = nullptr;
  RrdClient *rrdClient = nullptr;

  poolOwner->invoke([&]() {
    tcpClient = new DataArrayTcpClient("RrdTestClient");
    tcpClient->setReconnectTimeout(0);
    clientSocket = tcpClient->createSocket();
  }, true);

  // RrdClient binds its timer to socket->thread(), so construct it there
  clientSocket->thread()->invoke([&]() { rrdClient = new RrdClient(clientSocket, {&clientRrd0, &clientRrd1}); }, true);

  rrdClient->connectToHost("127.0.0.1", kPort);

  // 1. Initial sync of 5 items across both Rrd tracks
  EXPECT_MSG(wait_for([&] { return clientRrd0.count() == 5 && clientRrd1.count() == 5; }, 3000), "initial RrdClient sync failed: c0=" + std::to_string(clientRrd0.count()) + " c1=" + std::to_string(clientRrd1.count()));

  {
    DataArrayList items;
    clientRrd0.read(&items);
    EXPECT(items.size() == 5);
    if (items.size() == 5) {
      EXPECT(items.front() == DataArray("s0-1"));
      EXPECT(items.back() == DataArray("s0-5"));
    }
  }

  // 2. Lag > dbSize recovery: append 20 more items on server (total 25, server holds 16..25).
  //    Client (at 5) detects gap > dbSize (25 - 5 > 10), clears local Rrd, and resyncs 16..25.
  for (int i = 6; i <= 25; ++i) { serverRrd0.append(DataArray("s0-" + std::to_string(i))); }

  EXPECT_MSG(wait_for(
                 [&] {
    if (clientRrd0.count() != kDbSize) return false;
    DataArrayList items;
    clientRrd0.read(&items);
    return items.size() == kDbSize && items.front() == DataArray("s0-16") && items.back() == DataArray("s0-25");
  }, 4000),
             "RrdClient did not recover after server wrapped past dbSize");

  // Teardown in ownership order
  clientSocket->thread()->invoke([&]() { delete rrdClient; }, true);
  tcpClient->destroySocket(clientSocket);

  poolOwner->invoke([&]() {
    delete tcpClient;
    delete rrdServer;
    delete tcpServer;
  }, true);
}

// ============================================================================
// Concurrent transmit() limits (maxWriteBuffers / maxWriteSize) &
// errorString() thread-safety + reconnect clear
// ============================================================================
void test_da_transmit_limits_and_error_string_concurrency(AbstractThread *poolOwner) {
  lsNotice() << "=== transmit() limits (maxWriteBuffers / maxWriteSize) & errorString() concurrency ===";
  constexpr uint16_t kPort = 18995;

  // --------------------------------------------------------------------------
  // 1. Single-packet maxWriteSize overflow & concurrent errorString() reads
  // --------------------------------------------------------------------------
  DataArrayTcpServer *server = nullptr;
  bool listenOk = false;
  poolOwner->invoke([&]() {
    server = new DataArrayTcpServer("TransmitErrServer");
    listenOk = server->listen("127.0.0.1", kPort);
  }, true);
  EXPECT_MSG(server && listenOk, "TransmitErrServer listen failed");
  if (!server || !listenOk) {
    if (server) poolOwner->invoke([&]() { delete server; }, true);
    return;
  }

  DataArrayTcpClient *client = nullptr;
  poolOwner->invoke([&]() {
    client = new DataArrayTcpClient("TransmitErrClient");
    client->init(30000, 0, 10000, 1, 8, 16, 1024, 16, 1024);  // maxWriteSize = 1024
    client->setReconnectTimeout(0);
  }, true);

  DataArraySocket *socket = client->createSocket();
  std::atomic<bool> active {false};
  std::atomic<int> unconnCount {0};
  std::atomic<bool> stopReader {false};

  FunctionConnectionGuard guard;
  poolOwner->invoke([&]() {
    guard = client->connectionStateChanged.connect([&](const DataArraySocket *s) {
      if (s != socket) return;
      if (s->state() == AbstractSocket::State::Active) active.store(true, std::memory_order_release);
      else if (s->state() == AbstractSocket::State::Unconnected) unconnCount.fetch_add(1, std::memory_order_release);
    });
  }, true);

  client->connectToHost(socket, "127.0.0.1", kPort);
  EXPECT_MSG(wait_for([&] { return active.load(std::memory_order_acquire); }, 2000), "socket did not reach Active");

  // Background thread continuously reads errorString() while another thread triggers a transmit() error
  std::thread reader([&]() {
    while (!stopReader.load(std::memory_order_acquire)) {
      volatile auto err = socket->errorString();
      (void)err;
      std::this_thread::yield();
    }
  });

  DataArray big(2048, 'x');
  const bool txOk = socket->transmit(big, 1);
  const std::string errImmediatelyAfter = socket->errorString();

  EXPECT_MSG(!txOk, "transmit() exceeding maxWriteSize must return false");
  EXPECT_MSG(errImmediatelyAfter.find("Big transmit size: 2048") != std::string::npos, "expected immediate Big transmit size error, got: '" + errImmediatelyAfter + "'");
  EXPECT_MSG(waitForUnconnectedFires(unconnCount, 0, 2000), "socket did not disconnect after big transmit");

  stopReader.store(true, std::memory_order_release);
  reader.join();

  // Verify that the previous error string is cleared upon reconnection
  active.store(false, std::memory_order_release);
  client->connectToHost(socket, "127.0.0.1", kPort);
  EXPECT_MSG(wait_for([&] { return active.load(std::memory_order_acquire); }, 2000), "socket did not reconnect");
  EXPECT_MSG(socket->errorString().empty(), "errorString() must be cleared after reconnect, got: '" + socket->errorString() + "'");

  poolOwner->invoke([&]() { guard = {}; }, true);
  client->destroySocket(socket);
  poolOwner->invoke([&]() {
    delete client;
    delete server;
  }, true);

  // --------------------------------------------------------------------------
  // 2. Many transmit buffers (maxWriteBuffers exceeded) &
  //    Transmit overflow (cumulative queued bytes > maxWriteSize)
  // --------------------------------------------------------------------------
  {
    struct HoldPeer : public AbstractSocket {
      void pauseRead() { thread_->modifyPollDescriptor(fd_, AbstractThread::PollNo); }
    };

    ListenSocket *rawListener = nullptr;
    std::unique_ptr<HoldPeer> holdPeer;
    FunctionConnectionGuard acceptGuard;
    uint16_t holdPort = 0;

    poolOwner->invoke([&]() {
      rawListener = new ListenSocket;
      acceptGuard = rawListener->incoming.connect([&](int fd, const std::string &, bool *accept) {
        holdPeer = std::make_unique<HoldPeer>();
        holdPeer->setDescriptor(fd);
        holdPeer->pauseRead();  // Stop reading on server side so TCP window fills and wda grows
        *accept = true;
      });
      if (rawListener->listen("127.0.0.1", 0)) holdPort = rawListener->port();
    }, true);

    EXPECT_MSG(holdPort > 0, "rawListener.listen failed");

    if (holdPort > 0) {
      // Subcase A: Many transmit buffers (maxWriteBuffers = 4, maxWriteSize = 1 MiB)
      {
        DataArrayTcpClient *bufClient = nullptr;
        poolOwner->invoke([&]() {
          bufClient = new DataArrayTcpClient("MaxWriteBuffersClient");
          bufClient->init(30000, 0, 10000, 1, 8, 16, 1024 * 1024, 4, 1024 * 1024);
          bufClient->setReconnectTimeout(0);
        }, true);

        DataArraySocket *s = bufClient->createSocket();
        std::atomic<bool> isActive {false};
        std::atomic<int> unconn {0};

        FunctionConnectionGuard g;
        poolOwner->invoke([&]() {
          g = bufClient->connectionStateChanged.connect([&](const DataArraySocket *sock) {
            if (sock != s) return;
            if (sock->state() == AbstractSocket::State::Active) isActive.store(true, std::memory_order_release);
            else if (sock->state() == AbstractSocket::State::Unconnected) unconn.fetch_add(1, std::memory_order_release);
          });
        }, true);

        bufClient->connectToHost(s, "127.0.0.1", holdPort);
        EXPECT_MSG(wait_for([&] { return isActive.load(std::memory_order_acquire); }, 2000), "ManyBuffers socket did not connect");

        // Send 32 KiB chunks until the socket leaves Active (enters Closing on maxWriteBuffers = 4)
        DataArray chunk(32 * 1024, 'A');
        for (int i = 0; i < 256 && s->state() == AbstractSocket::State::Active; ++i) {
          s->transmit(chunk, i);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        EXPECT_MSG(wait_for([&] { return s->state() != AbstractSocket::State::Active; }, 2000), "socket did not trigger disconnect on Many transmit buffers");
        EXPECT_MSG(s->errorString().find("Many transmit buffers") != std::string::npos, "expected 'Many transmit buffers' error, got: '" + s->errorString() + "'");

        poolOwner->invoke([&]() {
          g = {};
          if (holdPeer) {
            holdPeer->close();
            holdPeer.reset();
          }
        }, true);
        bufClient->destroySocket(s);
        poolOwner->invoke([&]() { delete bufClient; }, true);
      }

      // Subcase B: Transmit overflow (maxWriteBuffers = 1024, maxWriteSize = 128 KiB)
      {
        DataArrayTcpClient *ovfClient = nullptr;
        poolOwner->invoke([&]() {
          ovfClient = new DataArrayTcpClient("MaxWriteSizeOverflowClient");
          ovfClient->init(30000, 0, 10000, 1, 8, 16, 1024 * 1024, 1024, 128 * 1024);
          ovfClient->setReconnectTimeout(0);
        }, true);

        DataArraySocket *s = ovfClient->createSocket();
        std::atomic<bool> isActive {false};
        std::atomic<int> unconn {0};

        FunctionConnectionGuard g;
        poolOwner->invoke([&]() {
          g = ovfClient->connectionStateChanged.connect([&](const DataArraySocket *sock) {
            if (sock != s) return;
            if (sock->state() == AbstractSocket::State::Active) isActive.store(true, std::memory_order_release);
            else if (sock->state() == AbstractSocket::State::Unconnected) unconn.fetch_add(1, std::memory_order_release);
          });
        }, true);

        ovfClient->connectToHost(s, "127.0.0.1", holdPort);
        EXPECT_MSG(wait_for([&] { return isActive.load(std::memory_order_acquire); }, 2000), "TransmitOverflow socket did not connect");

        // Send 32 KiB chunks (each < 128 KiB) until queued bytes (pending + size) exceed maxWriteSize (128 KiB)
        DataArray chunk(32 * 1024, 'B');
        for (int i = 0; i < 256 && s->state() == AbstractSocket::State::Active; ++i) {
          s->transmit(chunk, i);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        EXPECT_MSG(wait_for([&] { return s->state() != AbstractSocket::State::Active; }, 2000), "socket did not trigger disconnect on Transmit overflow");
        EXPECT_MSG(s->errorString().find("Transmit overflow") != std::string::npos, "expected 'Transmit overflow' error, got: '" + s->errorString() + "'");

        poolOwner->invoke([&]() {
          g = {};
          if (holdPeer) {
            holdPeer->close();
            holdPeer.reset();
          }
        }, true);
        ovfClient->destroySocket(s);
        poolOwner->invoke([&]() { delete ovfClient; }, true);
      }
    }

    poolOwner->invoke([&]() {
      acceptGuard = {};
      if (rawListener) {
        rawListener->close();
        delete rawListener;
      }
    }, true);
  }
}

// ============================================================================
// Incoming receive limits: Big received size, Many receive buffers &
// Receive overflow (maxReadBuffers / maxReadSize)
// ============================================================================
void test_da_receive_limits(AbstractThread *poolOwner) {
  lsNotice() << "=== receive() limits (maxReadBuffers / maxReadSize) ===";

  ListenSocket *rawListener = nullptr;
  FunctionConnectionGuard acceptGuard;
  uint16_t port = 0;

  // Server sends a burst of frames immediately upon accepting each client:
  //   mode 0: single oversized frame header (size = 2048 > maxReadSize = 1024)
  //   mode 1: 5 small frames (8 bytes each) to exceed maxReadBuffers = 3 while retained
  //   mode 2: 3 frames (400 bytes each = 1200 >= maxReadSize = 1024) while retained
  std::atomic<int> serverMode {0};

  auto sendFrame = [](int fd, uint32_t id, const std::string &payload) {
    uint64_t hdr = endian::to_le((static_cast<uint64_t>(id) << 32) | static_cast<uint32_t>(payload.size()));
    (void)!::write(fd, &hdr, sizeof(hdr));
    if (!payload.empty()) (void)!::write(fd, payload.data(), payload.size());
  };

  poolOwner->invoke([&]() {
    rawListener = new ListenSocket;
    acceptGuard = rawListener->incoming.connect([&](int fd, const std::string &, bool *accept) {
      const int mode = serverMode.load(std::memory_order_acquire);
      if (mode == 0) {
        // Advertise 2048-byte payload (exceeds maxReadSize = 1024); socket must disconnect on header
        uint64_t hdr = endian::to_le((static_cast<uint64_t>(1) << 32) | 2048u);
        (void)!::write(fd, &hdr, sizeof(hdr));
      } else if (mode == 1) {
        for (uint32_t i = 0; i < 5; ++i) sendFrame(fd, i, "12345678");
      } else if (mode == 2) {
        const std::string block(400, 'R');
        for (uint32_t i = 0; i < 4; ++i) sendFrame(fd, i, block);
      }
      // Keep server fd open until client disconnects so FIN does not race with errorString()
      ::shutdown(fd, SHUT_WR);
      std::thread([fd]() {
        char tmp[16];
        while (::recv(fd, tmp, sizeof(tmp), 0) > 0) {}
        ::close(fd);
      }).detach();
      *accept = true;
    });
    if (rawListener->listen("127.0.0.1", 0)) port = rawListener->port();
  }, true);

  EXPECT_MSG(port > 0, "rawListener.listen failed");
  if (port == 0) {
    poolOwner->invoke([&]() {
      acceptGuard = {};
      delete rawListener;
    }, true);
    return;
  }

  // --------------------------------------------------------------------------
  // Subcase A: Big received size (single frame > maxReadSize)
  // --------------------------------------------------------------------------
  {
    serverMode.store(0, std::memory_order_release);
    DataArrayTcpClient *client = nullptr;
    poolOwner->invoke([&]() {
      client = new DataArrayTcpClient("BigRecvSizeClient");
      client->init(30000, 0, 10000, 1, 8, 16, 1024, 16, 1024 * 1024);  // maxReadSize = 1024
      client->setReconnectTimeout(0);
    }, true);

    DataArraySocket *s = client->createSocket();
    std::atomic<int> unconn {0};
    FunctionConnectionGuard g;
    poolOwner->invoke([&]() {
      g = client->connectionStateChanged.connect([&](const DataArraySocket *sock) {
        if (sock == s && sock->state() == AbstractSocket::State::Unconnected) unconn.fetch_add(1, std::memory_order_release);
      });
    }, true);

    client->connectToHost(s, "127.0.0.1", port);
    EXPECT_MSG(waitForUnconnectedFires(unconn, 0, 2000), "socket did not disconnect on Big received size");
    EXPECT_MSG(s->errorString().find("Big received size: 2048") != std::string::npos, "expected 'Big received size: 2048' error, got: '" + s->errorString() + "'");

    poolOwner->invoke([&]() { g = {}; }, true);
    client->destroySocket(s);
    poolOwner->invoke([&]() { delete client; }, true);
  }

  // --------------------------------------------------------------------------
  // Subcase B: Many receive buffers (retained ReceivedData count >= maxReadBuffers)
  // --------------------------------------------------------------------------
  {
    serverMode.store(1, std::memory_order_release);
    DataArrayTcpClient *client = nullptr;
    poolOwner->invoke([&]() {
      client = new DataArrayTcpClient("ManyRecvBuffersClient");
      client->init(30000, 0, 10000, 1, 8, 3, 1024 * 1024, 16, 1024 * 1024);  // maxReadBuffers = 3
      client->setReconnectTimeout(0);
    }, true);

    DataArraySocket *s = client->createSocket();
    std::atomic<int> unconn {0};
    std::vector<DataArraySocket::ReceivedData> retained;
    FunctionConnectionGuardList guards;

    poolOwner->invoke([&]() {
      guards += client->connectionStateChanged.connect([&](const DataArraySocket *sock) {
        if (sock == s && sock->state() == AbstractSocket::State::Unconnected) unconn.fetch_add(1, std::memory_order_release);
      });
      // Hold shared_ptr references so receiveStats->count stays at maxReadBuffers (3)
      guards += client->received.connect([&](const DataArraySocket *sock, DataArraySocket::ReceivedData da, uint32_t) {
        if (sock == s) retained.push_back(std::move(da));
      });
    }, true);

    client->connectToHost(s, "127.0.0.1", port);
    EXPECT_MSG(waitForUnconnectedFires(unconn, 0, 2000), "socket did not disconnect on Many receive buffers");
    EXPECT_MSG(s->errorString().find("Many receive buffers") != std::string::npos, "expected 'Many receive buffers' error, got: '" + s->errorString() + "'");

    poolOwner->invoke([&]() {
      guards.clear();
      retained.clear();
    }, true);
    client->destroySocket(s);
    poolOwner->invoke([&]() { delete client; }, true);
  }

  // --------------------------------------------------------------------------
  // Subcase C: Receive overflow (retained ReceivedData bytes >= maxReadSize)
  // --------------------------------------------------------------------------
  {
    serverMode.store(2, std::memory_order_release);
    DataArrayTcpClient *client = nullptr;
    poolOwner->invoke([&]() {
      client = new DataArrayTcpClient("RecvOverflowClient");
      client->init(30000, 0, 10000, 1, 8, 16, 1024, 16, 1024 * 1024);  // maxReadBuffers = 16, maxReadSize = 1024
      client->setReconnectTimeout(0);
    }, true);

    DataArraySocket *s = client->createSocket();
    std::atomic<int> unconn {0};
    std::vector<DataArraySocket::ReceivedData> retained;
    FunctionConnectionGuardList guards;

    poolOwner->invoke([&]() {
      guards += client->connectionStateChanged.connect([&](const DataArraySocket *sock) {
        if (sock == s && sock->state() == AbstractSocket::State::Unconnected) unconn.fetch_add(1, std::memory_order_release);
      });
      // First 3 frames of 400 bytes each reach 1200 >= maxReadSize (1024); the 4th header triggers Receive overflow
      guards += client->received.connect([&](const DataArraySocket *sock, DataArraySocket::ReceivedData da, uint32_t) {
        if (sock == s) retained.push_back(std::move(da));
      });
    }, true);

    client->connectToHost(s, "127.0.0.1", port);
    EXPECT_MSG(waitForUnconnectedFires(unconn, 0, 2000), "socket did not disconnect on Receive overflow");
    EXPECT_MSG(s->errorString().find("Receive overflow") != std::string::npos, "expected 'Receive overflow' error, got: '" + s->errorString() + "'");

    poolOwner->invoke([&]() {
      guards.clear();
      retained.clear();
    }, true);
    client->destroySocket(s);
    poolOwner->invoke([&]() { delete client; }, true);
  }

  poolOwner->invoke([&]() {
    acceptGuard = {};
    rawListener->close();
    delete rawListener;
  }, true);
}

}  // namespace

int main(int, char **) {
  LogStream::setCompleted(&log_output);
  test_timer_single_and_guard();
  test_da_destroy_socket_owner_quit_race();

#ifdef _WIN32
  lsNotice() << "tests-main2: skipped on Windows (no POSIX raw sockets)";
  return 0;
#else
  Thread poolOwner("pool-owner");
  poolOwner.start();
  poolOwner.invoke([]() { Instance<ThreadPool>::create("MainTests2Pool"); }, true);

  Thread testMain("test-main");
  testMain.start();

  testMain.invoke([&poolOwner]() {
    DataArrayTcpClient *dac = nullptr;
    poolOwner.invoke([&dac]() {
      dac = new DataArrayTcpClient("DataArrayTcpMisc");
      dac->setConnectTimeout(500);
      dac->setReconnectTimeout(0);
    }, true);

    // ---- Cycle / teardown tests (shared client `dac`) ----------------
    test_da_connect_is_async(*dac);
    test_da_reconnect_after_failed_connect(*dac);
    test_da_rapid_accept_close(*dac);
    test_da_partial_frame_close(*dac);
    test_da_pool_teardown_on_last_socket(*dac);
    test_da_pool_reuse_after_teardown(*dac);
    test_da_state_sequence(*dac);
    test_da_no_reconnect_with_zero_timeout(*dac);
    test_tcp_server_roundtrip(&poolOwner, *dac);
    test_rrd_client_server_sync(&poolOwner);
    test_da_transmit_limits_and_error_string_concurrency(&poolOwner);
    test_da_receive_limits(&poolOwner);

    poolOwner.invoke([&dac]() {
      delete dac;
      dac = nullptr;
    }, true);

    // ---- sockets() API probes (each creates its own client on owner) --
    test_sockets_count(&poolOwner);
    test_sockets_visitor_visits_all(&poolOwner);
    test_sockets_visitor_runs_on_worker(&poolOwner);
    test_sockets_empty_pool(&poolOwner);
    test_sockets_sees_current_state(&poolOwner);
    test_sockets_per_pool(&poolOwner);
    test_sockets_after_all_destroyed(&poolOwner);
    test_sockets_server_side(&poolOwner);
    test_sockets_move_only_functor(&poolOwner);

    // ---- UAF window: server destroyed with live socket -----------------
    // Must run last among the server tests: it tears the workers down by
    // deleting the server, then immediately FINs the client. Kept after
    // all sockets() probes so it doesn't pollute their shared state.
    test_da_server_destroy_uaf_window(&poolOwner);

    // ---- Concurrent worker churn & findMinimalSocketsThread -------
    test_da_concurrent_worker_churn(&poolOwner);

    // ---- AddressResolver multi-socket regression (mock DNS) -------
    // Must run on testMain (not poolOwner): both MockDnsServer's
    // PollNotifiers and AddressResolver's c-ares channel are bound to
    // AbstractThread::current() at construction. waiter.wait() spins a
    // nested exec on testMain, processing both sets of poll events.
    test_address_resolver_single_socket();
    test_address_resolver_tcp_fallback();
    test_address_resolver_tcp_fallback_iterations();

    test_https_handshake_fail_timer_uaf(&poolOwner);
    test_http_uip_file_download(&poolOwner);

    // ---- quit() from a foreign thread (destroys the pool) ------------
    // Must run last: it tears down `dac`'s pool entirely. Since we
    // already deleted `dac`, this test uses its own client.
    DataArrayTcpClient *quitClient = nullptr;
    poolOwner.invoke([&]() {
      quitClient = new DataArrayTcpClient("DataArrayTcpQuitMisc");
      quitClient->setReconnectTimeout(0);
    }, true);
    if (quitClient) {
      test_da_quit_from_foreign_thread(*quitClient);
      poolOwner.invoke([&]() { delete quitClient; }, true);
    }

    poolOwner.invoke([]() { Instance<ThreadPool>::destroy(); }, true);
  }, true);

  if (g_failed.load()) {
    lsError() << LogStream::Color::Red << "tests-main2: " << g_failed.load() << '/' << g_total.load() << " checks failed";
    return 1;
  }
  lsNotice() << "tests-main2: " << g_total.load() << " checks passed";
  return 0;
#endif
}
