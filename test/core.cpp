// Core test suite.
// Groups:
//   A. FunctionConnector — pub/sub, policies, guards, concurrency.
//   B. AbstractThread   — ~Thread waits for a running task.
//   D. AbstractSocket   — HUP/ERR error classification.
//   E. AbstractThread::Waiter
// (Group C — MainThread re-exec — moved to test/main.cpp.)
//
// All groups share one main() and one EXPECT harness.

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <AsyncFw/FunctionConnector>
#include <AsyncFw/Thread>
#include <AsyncFw/Timer>
#include <AsyncFw/AbstractSocket>
#include <AsyncFw/LogStream>
#include <AsyncFw/TlsContext>

#ifndef _WIN32
  #include <poll.h>
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
#endif

static_assert(!std::is_copy_assignable_v<AsyncFw::FunctionConnector<>>);
static_assert(!std::is_move_assignable_v<AsyncFw::FunctionConnector<>>);
static_assert(!std::is_copy_assignable_v<AsyncFw::DataStream>);
static_assert(!std::is_move_assignable_v<AsyncFw::DataStream>);

static_assert(std::is_copy_assignable_v<AsyncFw::TlsContext>);
static_assert(!std::is_move_assignable_v<AsyncFw::TlsContext>);

static_assert(std::is_nothrow_move_constructible_v<AsyncFw::FunctionConnectionGuard>);
static_assert(std::is_nothrow_move_assignable_v<AsyncFw::FunctionConnectionGuard>);
static_assert(std::movable<AsyncFw::FunctionConnectionGuard>);

static_assert(std::is_nothrow_move_constructible_v<AsyncFw::LockData<int &>>);
static_assert(std::is_nothrow_move_constructible_v<AsyncFw::LockData<int &, AsyncFw::Mode::Lock::Shared>>);
static_assert(!std::is_nothrow_move_assignable_v<AsyncFw::LockData<int &>>);
static_assert(!std::is_nothrow_move_assignable_v<AsyncFw::LockData<int &, AsyncFw::Mode::Lock::Shared>>);

using namespace AsyncFw;
using Conn = AbstractFunctionConnector::Connection;

namespace {

void log_output(const LogStream::Message &message, uint8_t flags) {
  if ((message.type & 0x07) > 5) return;
  LogStream::console_output(message, flags);
}

// ============================================================================
// Test harness
// ============================================================================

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

#define EXPECT_MSG(cond, msg)                                                                               \
  do {                                                                                                      \
    ++g_total;                                                                                              \
    if (!(cond)) {                                                                                          \
      ++g_failed;                                                                                           \
      lsError() << LogStream::Color::Red << "FAIL" << __FILE__ << ':' << __LINE__ << #cond << "—" << (msg); \
    }                                                                                                       \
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

std::string intVecToString(const std::vector<int> &v) {
  std::string s;
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) s += ',';
    s += std::to_string(v[i]);
  }
  return s;
}

// Copy/move tracker — used to prove that multicast emit does not move-steal
// from the first subscriber (see comment in core/invocable.hpp).
struct Tracker {
  std::unique_ptr<int> p;
  static std::atomic<int> copies;
  static std::atomic<int> moves;

  explicit Tracker(int v) : p(std::make_unique<int>(v)) {}
  Tracker(const Tracker &o) : p(std::make_unique<int>(*o.p)) { ++copies; }
  Tracker(Tracker &&o) noexcept : p(std::move(o.p)) { ++moves; }
  Tracker &operator=(const Tracker &) = delete;
  Tracker &operator=(Tracker &&) = delete;
};
std::atomic<int> Tracker::copies {0};
std::atomic<int> Tracker::moves {0};

// ---------------------------------------------------------------------------
// TST — probe object for copy/move semantics verification.
// Usage from examples: logging ctors is enough to eyeball behaviour; here
// it is instrumented with counters so tests can assert exact invariants.
//
// Invariants enforced by tests:
//   - A subscriber receiving a value-parameter sees a valid val (!= -1).
//   - The sender's original object is not moved-from after lvalue emit.
//   - The sender's original object IS moved-from after xvalue emit.
//   - A TST captured into a lambda is not moved-from by emit.
//   - Direct/Sync emit does not move: moves_ unchanged.
//   - Queued emit moves from the per-task tuple into each subscriber
//     (the tuple is consumed by ~QueuedTask): moves_ == N (or N+1 for xvalue
//     emit, where the dispatcher's value-param is also move-initialized).
//   - Live-instance counter returns to baseline at test scope end.
// ---------------------------------------------------------------------------
struct TST {
  static std::atomic<int> copies_;
  static std::atomic<int> moves_;
  static std::atomic<int> live_;

  int val = 0;

  explicit TST(int v = 0) : val(v) {
    ++live_;
    lsDebug() << "ctor" << val;
  }
  TST(const TST &o) : val(o.val) {
    ++live_;
    ++copies_;
    lsDebug() << "copy" << val;
  }
  TST(TST &&o) noexcept : val(o.val) {
    o.val = -1;  // moved-from marker
    ++live_;
    ++moves_;
    lsDebug() << "move" << val;
  }
  TST &operator=(const TST &o) {
    val = o.val;
    ++copies_;
    lsDebug() << "copy=" << val;
    return *this;
  }
  TST &operator=(TST &&o) noexcept {
    if (this != &o) {
      val = o.val;
      o.val = -1;
      ++moves_;
      lsDebug() << "move=" << val;
    }
    return *this;
  }
  ~TST() {
    --live_;
    lsDebug() << "dtor" << val;
  }
};
// Free function keeps clang-analyzer's moved-from tracking out of tests that
// intentionally inspect a moved-from object (well-defined for TST: only int).
inline bool isMovedFrom(const TST &t) { return t.val == -1; }

std::atomic<int> TST::copies_ {0};
std::atomic<int> TST::moves_ {0};
std::atomic<int> TST::live_ {0};

// Convenience: baseline/restore copies/moves deltas per test.
struct TSTMeter {
  int copies;
  int moves;
  int live;
  TSTMeter() : copies(TST::copies_.load()), moves(TST::moves_.load()), live(TST::live_.load()) {}
  int copiesDelta() const { return TST::copies_.load() - copies; }
  int movesDelta() const { return TST::moves_.load() - moves; }
  int liveDelta() const { return TST::live_.load() - live; }
};

// ============================================================================
// Group A. FunctionConnector
// ============================================================================

void test_direct_same_thread() {
  FunctionConnector<int> fc;
  int got = 0;
  fc.connect<Conn::Direct>([&](int v) { got = v; });
  fc(42);
  EXPECT(got == 42);
}

void test_direct_zero_args() {
  FunctionConnector<> fc;
  int n = 0;
  fc.connect<Conn::Direct>([&]() { ++n; });
  fc();
  fc();
  EXPECT(n == 2);
}

void test_multiple_direct_subscribers() {
  FunctionConnector<int> fc;
  int a = 0, b = 0, c = 0;
  fc.connect<Conn::Direct>([&](int v) { a = v; });
  fc.connect<Conn::Direct>([&](int v) { b = v * 2; });
  fc.connect<Conn::Direct>([&](int v) { c = v * 3; });
  fc(5);
  EXPECT(a == 5);
  EXPECT(b == 10);
  EXPECT(c == 15);
}

void test_argument_copy_semantics_direct() {
  Tracker::copies = 0;
  Tracker::moves = 0;
  FunctionConnector<Tracker> fc;
  int seen1 = -1, seen2 = -1;
  fc.connect<Conn::Direct>([&](Tracker t) { seen1 = *t.p; });
  fc.connect<Conn::Direct>([&](Tracker t) { seen2 = *t.p; });

  Tracker original {7};
  int copies_before = Tracker::copies.load();
  fc(original);

  EXPECT(seen1 == 7);
  EXPECT(seen2 == 7);
  EXPECT(*original.p == 7);
  EXPECT(Tracker::copies.load() >= copies_before + 2);
}

void test_reentrant_direct() {
  FunctionConnector<int> fc;
  int count = 0;
  fc.connect<Conn::Direct>([&](int v) {
    ++count;
    if (v > 0) fc(v - 1);
  });
  fc(3);
  EXPECT(count == 4);  // 3, 2, 1, 0
}

void test_disconnect_during_emit() {
  FunctionConnector<int> fc;
  int a = 0, b = 0;
  FunctionConnectionGuard gb;

  FunctionConnectionGuard ga = fc.connect<Conn::Direct>([&](int) {
    ++a;
    gb = {};  // disconnect b
  });
  gb = fc.connect<Conn::Direct>([&](int) { ++b; });

  fc(0);
  EXPECT(a == 1);
  EXPECT(b == 1);
  fc(0);
  EXPECT(a == 2);
  EXPECT(b == 1);
}

void test_guard_raii() {
  FunctionConnector<int> fc;
  int n = 0;
  {
    FunctionConnectionGuard g = fc.connect<Conn::Direct>([&](int) { ++n; });
    fc(0);
    EXPECT(n == 1);
  }
  fc(0);
  EXPECT(n == 1);
}

void test_guard_move() {
  FunctionConnector<int> fc;
  int n = 0;
  FunctionConnectionGuard g1 = fc.connect<Conn::Direct>([&](int) { ++n; });
  EXPECT(static_cast<bool>(g1));
  FunctionConnectionGuard g2 = std::move(g1);
  EXPECT(!g1);
  EXPECT(static_cast<bool>(g2));
  fc(0);
  EXPECT(n == 1);
}

void test_guard_list() {
  FunctionConnector<int> fc;
  int n = 0;
  {
    FunctionConnectionGuardList gl;
    gl += fc.connect<Conn::Direct>([&](int) { n += 1; });
    gl += fc.connect<Conn::Direct>([&](int) { n += 10; });
    fc(0);
    EXPECT(n == 11);
  }
  fc(0);
  EXPECT(n == 11);
}

void test_auto_same_thread() {
  FunctionConnector<int> fc;
  int got = 0;
  fc.connect([&](int v) { got = v; });
  fc(11);
  EXPECT(got == 11);
}

void test_braced_init_list_and_ref_emit() {
  struct Pair {
    int a;
    std::string b;
  };

  // 1. Single argument by value: FunctionConnector<Pair>
  {
    FunctionConnector<Pair> fc;
    int gotA = 0;
    std::string gotB;
    fc.connect<Conn::Direct>([&](const Pair &p) {
      gotA = p.a;
      gotB = p.b;
    });

    fc({42, "hello"});
    EXPECT(gotA == 42);
    EXPECT(gotB == "hello");
  }

  // 2. Const reference parameter: FunctionConnector<const Pair &> (ApplicationNotifier pattern)
  {
    FunctionConnector<const Pair &> fc;
    int gotA = 0;
    std::string gotB;
    fc.connect<Conn::Direct>([&](const Pair &p) {
      gotA = p.a;
      gotB = p.b;
    });

    fc({7, "const-ref"});
    EXPECT(gotA == 7);
    EXPECT(gotB == "const-ref");
  }

  // 3. Multiple arguments: braced-init-list mixed with lvalue & Queued delivery
  {
    Thread target("braced-init-queued");
    target.start();

    FunctionConnector<Pair, int> fc;
    std::atomic<int> sum {0};
    std::atomic<bool> done {false};

    target.invoke([&]() {
      fc.connect<Conn::Queued>([&](Pair p, int extra) {
        sum = p.a + static_cast<int>(p.b.size()) + extra;
        done = true;
      });
    }, true);

    int extraVal = 100;
    fc({10, "abc"}, extraVal);

    EXPECT(wait_for([&] { return done.load(); }));
    EXPECT(sum.load() == 113);
  }

  // 4. Non-const lvalue reference parameter: FunctionConnector<int &>
  {
    FunctionConnector<int &> fc;
    fc.connect<Conn::Direct>([](int &v) { v += 15; });

    int value = 27;
    fc(value);
    EXPECT(value == 42);
  }

  // 5. Implicit type conversion on emit: const char* -> std::string / const std::string & (Direct & Queued)
  {
    FunctionConnector<std::string> fcDirect;
    std::string directGot;
    fcDirect.connect<Conn::Direct>([&](const std::string &s) { directGot = s; });

    fcDirect("literal-direct");
    EXPECT(directGot == "literal-direct");

    FunctionConnector<const std::string &> fcConstRef;
    std::string constRefGot;
    fcConstRef.connect<Conn::Direct>([&](const std::string &s) { constRefGot = s; });

    fcConstRef("literal-const-ref");
    EXPECT(constRefGot == "literal-const-ref");

    Thread target("implicit-conv-queued");
    target.start();

    FunctionConnector<std::string> fcQueued;
    std::string queuedGot;
    std::atomic<bool> done {false};

    target.invoke([&]() {
      fcQueued.connect<Conn::Queued>([&](std::string s) {
        queuedGot = std::move(s);
        done = true;
      });
    }, true);

    fcQueued("literal-queued");
    EXPECT(wait_for([&] { return done.load(); }));
    EXPECT(queuedGot == "literal-queued");
  }

  // 6. SFINAE / requires check with generic dispatch
  {
    FunctionConnector<int> fc;
    int got = 0;
    fc.connect<Conn::Direct>([&](int v) { got = v; });

    auto tryEmit = [](auto &connector, auto &&val) -> bool {
      if constexpr (requires { connector(std::forward<decltype(val)>(val)); }) {
        connector(std::forward<decltype(val)>(val));
        return true;
      } else {
        return false;
      }
    };

    EXPECT(tryEmit(fc, 42));
    EXPECT(got == 42);
    EXPECT(!tryEmit(fc, std::string("incompatible")));
  }
}

// ---------------------------------------------------------------------------
// TST — Direct path semantics
// ---------------------------------------------------------------------------

// Single Direct subscriber with a value-parameter receives a copy.
// Emit must not move from the sender's original.
void test_tst_direct_single_subscriber_no_move() {
  TSTMeter meter;
  {
    FunctionConnector<TST> fc;
    int seen = -1;
    fc.connect<Conn::Direct>([&](TST t) { seen = t.val; });

    TST original {7};
    int moves_before_emit = TST::moves_.load();
    fc(original);

    EXPECT(seen == 7);
    EXPECT(!isMovedFrom(original));
    EXPECT(original.val == 7);
    // Direct emit must not move.
    EXPECT(TST::moves_.load() == moves_before_emit);
  }
  EXPECT(meter.liveDelta() == 0);
}

// Three Direct subscribers, each sees a valid copy of the original value.
// Regression target: move-steal by the first subscriber (see invocable.hpp).
void test_tst_direct_multicast_no_move() {
  TSTMeter meter;
  {
    FunctionConnector<TST> fc;
    int v1 = -1, v2 = -1, v3 = -1;
    fc.connect<Conn::Direct>([&](TST t) { v1 = t.val; });
    fc.connect<Conn::Direct>([&](TST t) { v2 = t.val; });
    fc.connect<Conn::Direct>([&](TST t) { v3 = t.val; });

    TST original {42};
    int copies_before_emit = TST::copies_.load();
    int moves_before_emit = TST::moves_.load();
    fc(original);

    EXPECT(v1 == 42);
    EXPECT(v2 == 42);
    EXPECT(v3 == 42);
    EXPECT(!isMovedFrom(original));
    EXPECT(original.val == 42);
    EXPECT(TST::copies_.load() - copies_before_emit >= 3);
    EXPECT(TST::moves_.load() == moves_before_emit);
  }
  EXPECT(meter.liveDelta() == 0);
}

// Captured TST inside a lambda must survive emit unchanged.
// Covers both lvalue and rvalue capture at connect() time.
void test_tst_direct_lambda_capture_not_mutated() {
  TSTMeter meter;
  {
    FunctionConnector<TST> fc;

    TST cap_lv {111};
    auto lv_lambda = [cap_lv](TST t) { EXPECT_MSG(t.val == 42, "lv subscriber got t.val"); };
    fc.connect<Conn::Direct>(lv_lambda);

    TST cap_rv {222};
    fc.connect<Conn::Direct>([cap_rv](TST t) { EXPECT_MSG(t.val == 42, "rv subscriber got t.val"); });

    TST original {42};
    fc(original);
    fc(original);  // emit twice: neither capture must be moved-from

    EXPECT(!isMovedFrom(cap_lv));
    EXPECT(cap_lv.val == 111);
    EXPECT(!isMovedFrom(cap_rv));
    EXPECT(cap_rv.val == 222);
    EXPECT(!isMovedFrom(original));
  }
  EXPECT(meter.liveDelta() == 0);
}

// Lvalue emit: FunctionConnector::operator()(TST args) takes params by value,
// so emit implies 1 copy into `args`, then N copies for N value-param
// subscribers. Zero moves — invariants from invocable.hpp hold.
void test_tst_direct_exact_copy_count_lvalue() {
  TSTMeter meter;
  {
    FunctionConnector<TST> fc;
    int hits = 0;
    fc.connect<Conn::Direct>([&](TST) { ++hits; });
    fc.connect<Conn::Direct>([&](TST) { ++hits; });
    fc.connect<Conn::Direct>([&](TST) { ++hits; });

    TST original {7};
    int c0 = TST::copies_.load();
    int m0 = TST::moves_.load();
    fc(original);
    EXPECT(hits == 3);
    EXPECT(TST::copies_.load() - c0 == 3);  // 3 (subscribers), 0 intermediate copy
    EXPECT(TST::moves_.load() - m0 == 0);
  }
  EXPECT(meter.liveDelta() == 0);
}

// Prvalue emit: C++17 guaranteed copy elision constructs TST{7} directly into
// `args`. Zero moves, N copies (one per value-param subscriber).
void test_tst_direct_exact_copy_count_prvalue() {
  TSTMeter meter;
  {
    FunctionConnector<TST> fc;
    int hits = 0;
    fc.connect<Conn::Direct>([&](TST) { ++hits; });

    int c0 = TST::copies_.load();
    int m0 = TST::moves_.load();
    fc(TST {7});  // prvalue → guaranteed elision into param, no move
    EXPECT(hits == 1);
    EXPECT(TST::copies_.load() - c0 == 1);  // 1 subscriber
    EXPECT(TST::moves_.load() - m0 == 0);
  }
  EXPECT(meter.liveDelta() == 0);
}

// Xvalue emit: std::move(original) moves into `args` (1 move), then each
// subscriber still gets a valid copy. The sender's object becomes moved-from
// — this is the caller's responsibility, not a move-steal by the framework.
void test_tst_direct_exact_count_xvalue() {
  TSTMeter meter;
  {
    FunctionConnector<TST> fc;
    int hits = 0;
    fc.connect<Conn::Direct>([&](TST) { ++hits; });

    TST original {7};
    int c0 = TST::copies_.load();
    int m0 = TST::moves_.load();
    fc(std::move(original));  // xvalue → move-init into param
    EXPECT(hits == 1);
    EXPECT(TST::copies_.load() - c0 == 1);  // subscriber
    EXPECT(TST::moves_.load() - m0 == 0);
    EXPECT(!isMovedFrom(original));
  }
  EXPECT(meter.liveDelta() == 0);
}

// ---------------------------------------------------------------------------
// TST — Queued path semantics
// ---------------------------------------------------------------------------
//
// QueuedTask stores a per-task tuple (args_ = std::tuple<decay_t<Args>...>).
// The tuple lives exactly until ~QueuedTask, so moving from it into the
// subscriber's value-param is safe and intended — unlike Direct/Sync, where
// the dispatcher's parameter is shared across the emit loop and must be
// copied.
//
// std::apply(*f_, args_) calls AbstractFunction::operator()(Args&...)
// (lvalue-ref), then Function::operator() forwards Args to the subscriber:
//   operator()(Args&... args) { f_(std::forward<Args>(args)...); }
// std::forward<TST>(lvalue) yields an xvalue → move into the value-param
// subscriber. So the tuple element is moved-from, but it is per-task and
// about to be destroyed anyway.
//
// Expected deltas:
//   lvalue emit: 1 copy (param) + N copies (tuple) + N moves (apply→subscriber).
//   xvalue emit: 1 move (param) + N copies (tuple) + N moves (apply→subscriber).
// Zero move-steal: each subscriber receives its own per-task tuple element.

void test_tst_queued_cross_thread_per_task_move() {
  TSTMeter meter;
  {
    Thread target("tst-queued");
    target.start();

    FunctionConnector<TST> fc;
    std::atomic<int> v1 {-1}, v2 {-1};
    std::atomic<int> hits {0};

    target.invoke([&]() {
      fc.connect<Conn::Queued>([&](TST t) {
        v1 = t.val;
        ++hits;
      });
      fc.connect<Conn::Queued>([&](TST t) {
        v2 = t.val;
        ++hits;
      });
    }, true);

    TST original {7};
    int c0 = TST::copies_.load();
    int m0 = TST::moves_.load();
    fc(original);

    EXPECT(wait_for([&] { return hits.load() == 2; }));
    EXPECT(v1.load() == 7);
    EXPECT(v2.load() == 7);
    EXPECT(!isMovedFrom(original));
    EXPECT(original.val == 7);
    // lvalue emit: 1 shared Tuple copy + 2 subscriber copies.
    EXPECT_MSG(TST::copies_.load() - c0 == 3, "copies delta=" + std::to_string(TST::copies_.load() - c0) + " (expected 3: 1 shared tuple + 2 subscribers)");
    EXPECT_MSG(TST::moves_.load() - m0 == 0, "moves delta=" + std::to_string(TST::moves_.load() - m0) + " (expected 0)");
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_tst_queued_cross_thread_xvalue() {
  TSTMeter meter;
  {
    Thread target("tst-queued-xv");
    target.start();

    FunctionConnector<TST> fc;
    std::atomic<int> v1 {-1}, v2 {-1};
    std::atomic<int> hits {0};

    target.invoke([&]() {
      fc.connect<Conn::Queued>([&](TST t) {
        v1 = t.val;
        ++hits;
      });
      fc.connect<Conn::Queued>([&](TST t) {
        v2 = t.val;
        ++hits;
      });
    }, true);

    TST original {7};
    int c0 = TST::copies_.load();
    int m0 = TST::moves_.load();
    fc(std::move(original));

    EXPECT(wait_for([&] { return hits.load() == 2; }));
    EXPECT(v1.load() == 7);
    EXPECT(v2.load() == 7);
    EXPECT(isMovedFrom(original));
    // xvalue emit: 1 move into shared Tuple + 2 subscriber copies.
    EXPECT_MSG(TST::copies_.load() - c0 == 2, "copies delta=" + std::to_string(TST::copies_.load() - c0) + " (expected 2: subscribers only)");
    EXPECT_MSG(TST::moves_.load() - m0 == 1, "moves delta=" + std::to_string(TST::moves_.load() - m0) + " (expected 1: shared tuple init)");
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_tst_mixed_direct_queued_xvalue() {
  TSTMeter meter;
  {
    Thread target("tst-mixed-xv");
    target.start();

    FunctionConnector<TST> fc;
    int directVal = -1;
    std::atomic<int> queuedVal {-1};
    std::atomic<bool> done {false};

    // 1. Direct slot registered first
    fc.connect<Conn::Direct>([&](TST t) { directVal = t.val; });

    // 2. Queued slot registered second
    target.invoke([&]() {
      fc.connect<Conn::Queued>([&](TST t) {
        queuedVal = t.val;
        done = true;
      });
    }, true);

    // 3. Direct slot registered after Queued (must read from shared Tuple, not moved-from original)
    int directAfterVal = -1;
    fc.connect<Conn::Direct>([&](TST t) { directAfterVal = t.val; });

    TST original {77};
    int c0 = TST::copies_.load();
    int m0 = TST::moves_.load();
    fc(std::move(original));

    EXPECT(wait_for([&] { return done.load(); }));
    EXPECT(directVal == 77);
    EXPECT(queuedVal.load() == 77);
    EXPECT(directAfterVal == 77);
    EXPECT(isMovedFrom(original));
    // 1 move into shared Tuple + 3 value-param copies (2 Direct + 1 Queued)
    EXPECT_MSG(TST::copies_.load() - c0 == 3, "copies delta=" + std::to_string(TST::copies_.load() - c0) + " (expected 3)");
    EXPECT_MSG(TST::moves_.load() - m0 == 1, "moves delta=" + std::to_string(TST::moves_.load() - m0) + " (expected 1)");
  }
  EXPECT(meter.liveDelta() == 0);
}

// ---------------------------------------------------------------------------
// TST — Sync path semantics
// ---------------------------------------------------------------------------

void test_tst_sync_cross_thread_no_move() {
  TSTMeter meter;
  {
    Thread target("tst-sync");
    target.start();

    FunctionConnector<TST> fc;
    std::atomic<int> v1 {-1}, v2 {-1};
    std::atomic<int> hits {0};

    target.invoke([&]() {
      fc.connect<Conn::Sync>([&](TST t) {
        v1 = t.val;
        ++hits;
      });
      fc.connect<Conn::Sync>([&](TST t) {
        v2 = t.val;
        ++hits;
      });
    }, true);

    TST original {7};
    int c0 = TST::copies_.load();
    int m0 = TST::moves_.load();
    fc(original);

    EXPECT(hits.load() == 2);
    EXPECT(v1.load() == 7);
    EXPECT(v2.load() == 7);
    EXPECT(!isMovedFrom(original));
    EXPECT(original.val == 7);
    // Sync: invoke(Args&...) copy, no move.
    EXPECT(TST::moves_.load() - m0 == 0);
    EXPECT(TST::copies_.load() - c0 >= 2);
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_tst_sync_cross_thread_xvalue() {
  TSTMeter meter;
  {
    Thread target("tst-sync-xv");
    target.start();

    FunctionConnector<TST> fc;
    std::atomic<int> v1 {-1}, v2 {-1};
    std::atomic<int> hits {0};

    target.invoke([&]() {
      fc.connect<Conn::Sync>([&](TST t) {
        v1 = t.val;
        ++hits;
      });
      fc.connect<Conn::Sync>([&](TST t) {
        v2 = t.val;
        ++hits;
      });
    }, true);

    TST original {7};
    int m0 = TST::moves_.load();
    fc(std::move(original));

    EXPECT(hits.load() == 2);
    EXPECT(v1.load() == 7);
    EXPECT(v2.load() == 7);
    EXPECT(!isMovedFrom(original));
    // Only the param init from xvalue; invoke() is copy.
    EXPECT(TST::moves_.load() - m0 == 0);
  }
  EXPECT(meter.liveDelta() == 0);
}

// ---------------------------------------------------------------------------
// TST — Policies (DirectOnly / QueuedOnly / SyncOnly)
// ---------------------------------------------------------------------------

void test_tst_policy_direct_only_no_move() {
  TSTMeter meter;
  {
    FunctionConnector<TST>::Policy<AbstractFunctionConnector::DirectOnly> fc;
    int v1 = -1, v2 = -1;
    fc.connect([&](TST t) { v1 = t.val; });
    fc.connect([&](TST t) { v2 = t.val; });

    TST original {7};
    int c0 = TST::copies_.load();
    int m0 = TST::moves_.load();
    fc(original);

    EXPECT(v1 == 7);
    EXPECT(v2 == 7);
    EXPECT(!isMovedFrom(original));
    EXPECT(TST::copies_.load() - c0 >= 2);
    EXPECT(TST::moves_.load() - m0 == 0);
  }
  EXPECT(meter.liveDelta() == 0);
}

// QueuedOnly: per-task tuple move applies; do not pin exact counts.
void test_tst_policy_queued_only() {
  TSTMeter meter;
  {
    Thread target("tst-qonly");
    target.start();

    FunctionConnector<TST>::Policy<AbstractFunctionConnector::QueuedOnly> fc;
    std::atomic<int> v1 {-1}, v2 {-1};
    std::atomic<int> hits {0};

    target.invoke([&]() {
      fc.connect([&](TST t) {
        v1 = t.val;
        ++hits;
      });
      fc.connect([&](TST t) {
        v2 = t.val;
        ++hits;
      });
    }, true);

    TST original {7};
    fc(original);

    EXPECT(wait_for([&] { return hits.load() == 2; }));
    EXPECT(v1.load() == 7);
    EXPECT(v2.load() == 7);
    EXPECT(!isMovedFrom(original));
    // No invariant on moves: Queued uses per-task tuple move by design.
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_tst_policy_sync_only_no_move() {
  TSTMeter meter;
  {
    Thread target("tst-sonly");
    target.start();

    FunctionConnector<TST>::Policy<AbstractFunctionConnector::SyncOnly> fc;
    std::atomic<int> v1 {-1}, v2 {-1};
    std::atomic<int> hits {0};

    target.invoke([&]() {
      fc.connect([&](TST t) {
        v1 = t.val;
        ++hits;
      });
      fc.connect([&](TST t) {
        v2 = t.val;
        ++hits;
      });
    }, true);

    TST original {7};
    int m0 = TST::moves_.load();
    fc(original);

    EXPECT(hits.load() == 2);
    EXPECT(v1.load() == 7);
    EXPECT(v2.load() == 7);
    EXPECT(!isMovedFrom(original));
    EXPECT(TST::moves_.load() - m0 == 0);
  }
  EXPECT(meter.liveDelta() == 0);
}

// ---------------------------------------------------------------------------
// TST — Emit from plain std::thread
// ---------------------------------------------------------------------------
// FunctionConnector::operator() never calls AbstractThread::current() on the
// emit path, regardless of connection policy.

void test_tst_emit_from_std_thread_direct() {
  TSTMeter meter;
  {
    FunctionConnector<TST> fc;
    std::atomic<int> hits {0};
    std::atomic<int> invalidHits {0};
    fc.connect<Conn::Direct>([&](TST t) {
      if (t.val != 7) ++invalidHits;
      ++hits;
    });

    std::thread emitter([&]() {
      TST local {7};
      fc(local);
    });
    emitter.join();

    EXPECT(hits.load() == 1);
    EXPECT(invalidHits.load() == 0);
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_tst_emit_from_std_thread_queued() {
  TSTMeter meter;
  {
    Thread target("tst-std-emit-q");
    target.start();

    FunctionConnector<TST> fc;
    std::atomic<int> hits {0};
    std::atomic<int> invalidHits {0};
    std::atomic<AbstractThread *> observed {};

    target.invoke([&]() {
      fc.connect<Conn::Queued>([&](TST t) {
        if (t.val != 7) ++invalidHits;
        observed = AbstractThread::current();
        ++hits;
      });
    }, true);

    std::thread emitter([&]() {
      TST local {7};
      fc(local);
    });
    emitter.join();

    EXPECT(wait_for([&] { return hits.load() == 1; }));
    EXPECT(invalidHits.load() == 0);
    EXPECT(observed.load() == &target);
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_tst_emit_from_std_thread_sync() {
  TSTMeter meter;
  {
    Thread target("tst-std-emit-s");
    target.start();

    FunctionConnector<TST> fc;
    std::atomic<int> hits {0};
    std::atomic<int> invalidHits {0};

    target.invoke([&]() {
      fc.connect<Conn::Sync>([&](TST t) {
        if (t.val != 7) ++invalidHits;
        ++hits;
      });
    }, true);

    std::thread emitter([&]() {
      TST local {7};
      fc(local);
    });
    emitter.join();

    EXPECT(hits.load() == 1);
    EXPECT(invalidHits.load() == 0);
  }
  EXPECT(meter.liveDelta() == 0);
}

// ---------------------------------------------------------------------------
// TST — Lambda capture read inside subscriber (Queued)
// ---------------------------------------------------------------------------
// Mirror of example/FunctionConnector/main.cpp: TST captured into a lambda
// connected Queued, then read inside the subscriber on every emit.
//
// Emit counters reflect per-task tuple move (see Group D header):
//   lvalue emit: 1 param copy + 2 tuple copies + 2 subscriber moves
//                = c_emit=3, m_emit=2.
// Counters must be read AFTER both queued tasks complete (wait_for) because
// the subscriber-side moves run on the target thread.
void test_tst_queued_lambda_capture_read_inside_subscriber() {
  TSTMeter meter;
  {
    Thread target("tst-cap-queued");
    target.start();

    FunctionConnector<int, TST> fc;
    std::atomic<int> hits {0};
    std::atomic<int> captureOk {0};
    std::atomic<int> captureBad {0};

    int c_before_connect = TST::copies_.load();
    int m_before_connect = TST::moves_.load();

    TST captured_lv {999};
    auto lambda = [&, captured_lv](int, TST tst) {
      if (captured_lv.val == 999 && tst.val == 42) ++captureOk;
      else ++captureBad;
      ++hits;
    };

    TST captured_rv {777};
    target.invoke([&]() {
      fc.connect<Conn::Queued>(lambda);
      fc.connect<Conn::Queued>([&, captured_rv](int, TST tst) {
        if (captured_rv.val == 777 && tst.val == 42) ++captureOk;
        else ++captureBad;
        ++hits;
      });
    }, true);

    int c_connect = TST::copies_.load() - c_before_connect;
    int m_connect = TST::moves_.load() - m_before_connect;
    EXPECT_MSG(c_connect == 3, "c_connect=" + std::to_string(c_connect) + " (expected 3: 2 for lv lambda, 1 for rv capture)");
    EXPECT_MSG(m_connect == 1, "m_connect=" + std::to_string(m_connect) + " (expected 1: rv lambda moved into Function)");

    EXPECT(!isMovedFrom(captured_lv));
    EXPECT(!isMovedFrom(captured_rv));
    EXPECT(captured_lv.val == 999);
    EXPECT(captured_rv.val == 777);

    TST arg {42};
    int c_before_emit = TST::copies_.load();
    int m_before_emit = TST::moves_.load();
    fc(0, arg);

    EXPECT(wait_for([&] { return hits.load() == 2; }));

    int c_emit = TST::copies_.load() - c_before_emit;
    int m_emit = TST::moves_.load() - m_before_emit;
    // lvalue emit with 2 Queued subscribers: 1 shared Tuple copy + 2 subscriber copies.
    EXPECT_MSG(c_emit == 3, "c_emit=" + std::to_string(c_emit) + " m_emit=" + std::to_string(m_emit) + " (expected 3 copies / 0 moves)");
    EXPECT_MSG(m_emit == 0, "m_emit=" + std::to_string(m_emit) + " (expected 0)");

    EXPECT(captureBad.load() == 0);
    EXPECT(captureOk.load() == 2);

    EXPECT(!isMovedFrom(captured_lv));
    EXPECT(!isMovedFrom(captured_rv));
    EXPECT(captured_lv.val == 999);
    EXPECT(captured_rv.val == 777);
    EXPECT(!isMovedFrom(arg));
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_tst_direct_and_sync_lambda_capture_counts() {
  TSTMeter meter;
  {
    Thread target("tst-cap-sync");
    target.start();

    FunctionConnector<int> fcDirect;
    FunctionConnector<int> fcSync;

    TST capLv {100};
    auto lvalLambda = [capLv](int) { (void)capLv.val; };

    // 1. Direct connect: lvalue lambda -> 1 copy, 0 moves; rvalue lambda -> 0 copies, 1 move
    {
      const int c0 = TST::copies_.load();
      const int m0 = TST::moves_.load();
      FunctionConnectionGuard g1 = fcDirect.connect<Conn::Direct>(lvalLambda);
      EXPECT_MSG(TST::copies_.load() - c0 == 1, "Direct connect(lvalue) copies=" + std::to_string(TST::copies_.load() - c0) + " (expected 1)");
      EXPECT_MSG(TST::moves_.load() - m0 == 0, "Direct connect(lvalue) moves=" + std::to_string(TST::moves_.load() - m0) + " (expected 0)");

      const int c1 = TST::copies_.load();
      const int m1 = TST::moves_.load();
      FunctionConnectionGuard g2 = fcDirect.connect<Conn::Direct>([cap = TST {200}](int) { (void)cap.val; });
      EXPECT_MSG(TST::copies_.load() - c1 == 0, "Direct connect(rvalue) copies=" + std::to_string(TST::copies_.load() - c1) + " (expected 0)");
      EXPECT_MSG(TST::moves_.load() - m1 == 1, "Direct connect(rvalue) moves=" + std::to_string(TST::moves_.load() - m1) + " (expected 1)");

      const int c2 = TST::copies_.load();
      const int m2 = TST::moves_.load();
      fcDirect(1);
      EXPECT_MSG(TST::copies_.load() - c2 == 0, "Direct emit copies=" + std::to_string(TST::copies_.load() - c2) + " (expected 0)");
      EXPECT_MSG(TST::moves_.load() - m2 == 0, "Direct emit moves=" + std::to_string(TST::moves_.load() - m2) + " (expected 0)");
    }

    // 2. Sync connect & emit: captures must not be copied/moved during emit
    {
      FunctionConnectionGuard g1;
      FunctionConnectionGuard g2;
      target.invoke([&]() {
        const int c0 = TST::copies_.load();
        const int m0 = TST::moves_.load();
        g1 = fcSync.connect<Conn::Sync>(lvalLambda);
        EXPECT_MSG(TST::copies_.load() - c0 == 1, "Sync connect(lvalue) copies=" + std::to_string(TST::copies_.load() - c0) + " (expected 1)");
        EXPECT_MSG(TST::moves_.load() - m0 == 0, "Sync connect(lvalue) moves=" + std::to_string(TST::moves_.load() - m0) + " (expected 0)");

        const int c1 = TST::copies_.load();
        const int m1 = TST::moves_.load();
        g2 = fcSync.connect<Conn::Sync>([cap = TST {300}](int) { (void)cap.val; });
        EXPECT_MSG(TST::copies_.load() - c1 == 0, "Sync connect(rvalue) copies=" + std::to_string(TST::copies_.load() - c1) + " (expected 0)");
        EXPECT_MSG(TST::moves_.load() - m1 == 1, "Sync connect(rvalue) moves=" + std::to_string(TST::moves_.load() - m1) + " (expected 1)");
      }, true);

      const int c2 = TST::copies_.load();
      const int m2 = TST::moves_.load();
      fcSync(1);
      EXPECT_MSG(TST::copies_.load() - c2 == 0, "Sync emit copies=" + std::to_string(TST::copies_.load() - c2) + " (expected 0)");
      EXPECT_MSG(TST::moves_.load() - m2 == 0, "Sync emit moves=" + std::to_string(TST::moves_.load() - m2) + " (expected 0)");

      target.invoke([&]() {
        g1 = {};
        g2 = {};
      }, true);
    }
  }
  EXPECT(meter.liveDelta() == 0);
}

// ---------------------------------------------------------------------------
// TST — Concurrency stress
// ---------------------------------------------------------------------------

void test_tst_concurrent_emit_direct_stress() {
  constexpr int kThreads = 8;
  constexpr int kIterations = 200;
  constexpr int kSubscribers = 3;

  TSTMeter meter;
  {
    FunctionConnector<TST> fc;
    std::atomic<int> hits {0};
    std::atomic<int> invalidHits {0};
    std::atomic<int> movedFromHits {0};

    for (int s = 0; s < kSubscribers; ++s) {
      fc.connect<Conn::Direct>([&](TST t) {
        if (t.val < 0) ++movedFromHits;
        else if (t.val >= kThreads) ++invalidHits;
        hits.fetch_add(1, std::memory_order_relaxed);
      });
    }

    int m0 = TST::moves_.load();

    std::vector<std::thread> emitters;
    emitters.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
      emitters.emplace_back([&fc, i]() {
        for (int k = 0; k < kIterations; ++k) {
          TST local {i};
          fc(local);
        }
      });
    }
    for (auto &t : emitters) t.join();

    EXPECT(hits.load() == kThreads * kIterations * kSubscribers);
    EXPECT(movedFromHits.load() == 0);
    EXPECT(invalidHits.load() == 0);
    EXPECT(TST::moves_.load() == m0);
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_tst_concurrent_emit_and_connect_stress() {
  constexpr int kEmitters = 4;
  constexpr int kIterations = 100;

  TSTMeter meter;
  {
    FunctionConnector<TST> fc;
    std::atomic<int> movedFromHits {0};
    std::atomic<int> invalidHits {0};
    std::atomic<bool> stop {false};

    for (int s = 0; s < 2; ++s) {
      fc.connect<Conn::Direct>([&](TST t) {
        if (t.val < 0) ++movedFromHits;
        else if (t.val >= kEmitters) ++invalidHits;
      });
    }

    std::vector<std::thread> emitters;
    emitters.reserve(kEmitters);
    for (int i = 0; i < kEmitters; ++i) {
      emitters.emplace_back([&fc, i]() {
        for (int k = 0; k < kIterations; ++k) {
          TST local {i};
          fc(local);
        }
      });
    }

    Thread churn("tst-churn");
    churn.start();
    churn.invoke([&]() {
      while (!stop.load()) {
        FunctionConnectionGuard g = fc.connect<Conn::Direct>([&](TST t) {
          if (t.val < 0) ++movedFromHits;
          else if (t.val >= kEmitters) ++invalidHits;
        });
        std::this_thread::yield();
      }
    });

    for (auto &t : emitters) t.join();
    stop = true;
    churn.invoke([]() {}, true);

    EXPECT(movedFromHits.load() == 0);
    EXPECT(invalidHits.load() == 0);
  }
  EXPECT(meter.liveDelta() == 0);
}

// Regression guard for Tuple ref-counting in FunctionConnector::operator():
// The emitter loop MUST hold its own reference to Tuple (ref initialized to 1
// and released after the loop). If ref starts at 0 and the emitter does not
// hold a reference, a fast Queued worker can finish and delete Tuple while
// operator() is still iterating over subsequent Queued/Sync slots -> UAF.
void test_tst_queued_tuple_lifetime_race() {
  constexpr int kIterations = 300;
  TSTMeter meter;
  {
    Thread w1("tuple-race-w1");
    Thread w2("tuple-race-w2");
    w1.start();
    w2.start();

    FunctionConnector<TST> fc;
    std::atomic<int> hits {0};
    std::atomic<int> badValues {0};

    w1.invoke([&]() {
      fc.connect<Conn::Queued>([&](TST t) {
        if (t.val != 42) ++badValues;
        hits.fetch_add(1, std::memory_order_relaxed);
      });
    }, true);

    // Direct slot in the middle widens the window for w1 to finish and destroy
    // its QueuedTask before operator() reaches w2's QueuedTask.
    fc.connect<Conn::Direct>([&](TST t) {
      if (t.val != 42) ++badValues;
      std::this_thread::yield();
    });

    w2.invoke([&]() {
      fc.connect<Conn::Queued>([&](TST t) {
        if (t.val != 42) ++badValues;
        hits.fetch_add(1, std::memory_order_relaxed);
      });
    }, true);

    for (int i = 0; i < kIterations; ++i) {
      TST arg {42};
      fc(arg);
    }

    EXPECT(wait_for([&] { return hits.load() == kIterations * 2; }, 5000));
    w1.invoke([]() {}, true);
    w2.invoke([]() {}, true);

    EXPECT_MSG(badValues.load() == 0, "corrupted Tuple read in Queued slot: badValues=" + std::to_string(badValues.load()));
  }
  EXPECT(meter.liveDelta() == 0);
}

void test_policy_direct_only() {
  FunctionConnector<int>::Policy<AbstractFunctionConnector::DirectOnly> fc;
  auto caller_id = std::this_thread::get_id();
  bool same = false;
  fc.connect([&](int) { same = (std::this_thread::get_id() == caller_id); });
  fc(0);
  EXPECT(same);
}

void test_queued_cross_thread() {
  Thread target("test-queued");
  target.start();

  FunctionConnector<int> fc;
  std::atomic<int> got {0};
  std::atomic<bool> done {false};

  target.invoke([&]() {
    fc.connect<Conn::Queued>([&](int v) {
      got = v;
      done = true;
    });
  }, true);

  fc(99);
  EXPECT(wait_for([&] { return done.load(); }));
  EXPECT(got == 99);
}

void test_sync_cross_thread() {
  Thread target("test-sync");
  target.start();

  FunctionConnector<int> fc;
  std::atomic<int> got {0};

  target.invoke([&]() { fc.connect<Conn::Sync>([&](int v) { got = v; }); }, true);

  fc(123);
  EXPECT(got == 123);
}

void test_queued_deferred_not_inline() {
  Thread target("test-deferred");
  target.start();

  bool seen_inline = false;
  std::atomic<int> got {0};
  std::atomic<bool> ready {false};

  target.invoke([&]() {
    FunctionConnector<int> fc;
    fc.connect<Conn::Queued>([&](int v) {
      got = v;
      seen_inline = true;
    });
    fc(7);
    EXPECT(!seen_inline);
    Timer::single(20, [&]() { ready = true; });
  }, true);

  EXPECT(wait_for([&] { return ready.load(); }));
  EXPECT(got == 7);
  EXPECT(seen_inline);
}

class Emitter {
public:
  FunctionConnector<int>::Protected<Emitter> signal;
  void fire(int v) { signal(v); }
};

void test_protected_emitter() {
  Emitter e;
  int got = 0;
  e.signal.connect<Conn::Direct>([&](int v) { got = v; });
  e.fire(55);
  EXPECT(got == 55);
}

void test_independent_connections() {
  FunctionConnector<int> fc;
  int n = 0;
  auto callable = [&](int) { ++n; };
  auto &c1 = fc.connect<Conn::Direct>(callable);
  auto &c2 = fc.connect<Conn::Direct>(callable);

  fc(0);
  EXPECT(n == 2);

  {
    FunctionConnectionGuard g(c1);
    fc(0);
    EXPECT(n == 4);
  }

  fc(0);
  EXPECT(n == 5);
  (void)c2;
}

void test_guard_destroy_during_concurrent_emit() {
  FunctionConnector<int> fc;
  std::atomic<int> received {0};
  std::atomic<bool> stop {false};

  FunctionConnectionGuard *guard = new FunctionConnectionGuard(fc.connect<Conn::Direct>([&](int v) {
    received.fetch_add(v, std::memory_order_relaxed);
    std::this_thread::yield();
  }));

  std::thread emitter([&]() {
    while (!stop.load(std::memory_order_relaxed)) {
      fc(1);
      std::this_thread::yield();
    }
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  delete guard;
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  stop = true;
  emitter.join();

  lsNotice() << "test_guard_destroy_during_concurrent_emit: received =" << received.load();
  EXPECT(received.load() > 0);
}

// Guard destroyed in one AsyncFw::Thread, connector destroyed in another.
//
// Declaration order matters:
//   Lambdas sent via invoke() run asynchronously and read ready/go/done by
//   reference. C++ destroys locals in reverse declaration order. If ready/go
//   are declared after tA/tB, they are destroyed before ~Thread, while the
//   lambdas still run — ASan reports stack-use-after-scope.
//
// Why done:
//   ~Thread blocks until exec() actually finishes, but relying on that alone
//   is fragile (implicit contract). done makes "both lambdas finished reading
//   go/ready" explicit before leaving the scope.
void test_guard_and_connector_concurrent_destroy_asyncfw() {
  Thread tA("destroy-guard");
  Thread tB("destroy-connector");
  tA.start();
  tB.start();
  for (int i = 0; i < 1000; ++i) {
    std::atomic<int> ready {0};
    std::atomic<bool> go {false};
    std::atomic<int> done {0};

    auto *fc = new FunctionConnector<int>;
    auto *g = new FunctionConnectionGuard(fc->connect<Conn::Direct>([](int) {}));

    tA.invoke([&]() {
      ready.fetch_add(1);
      while (!go.load()) std::this_thread::yield();
      delete g;
      g = nullptr;
      done.fetch_add(1);
    });
    tB.invoke([&]() {
      ready.fetch_add(1);
      while (!go.load()) std::this_thread::yield();
      delete fc;
      fc = nullptr;
      done.fetch_add(1);
    });

    while (ready.load() < 2) std::this_thread::yield();
    go = true;
    while (done.load() < 2) std::this_thread::yield();
    // ~tB, ~tA run here in reverse declaration order.
  }
  EXPECT(true);
}

// ---------------------------------------------------------------------------
// Group A''. Invocation order
// ---------------------------------------------------------------------------
//
// operator() builds the dispatch list `_il` under list->mutex by iterating
// `list` (std::vector that connect() push_backs into, and erase() keeps
// ordered on disconnect). It then walks `_il` front-to-back. This pins:
//
//   Direct / Sync: invoked inline in _il order → connect() order, always.
//   Queued (same target thread): invokeTask() is FIFO, target-side
//     process_tasks() drains FIFO → connect() order preserved.
//   Auto (same thread): degrades to Direct → connect() order.
//   Mixed Direct + Queued: order is preserved *within* each kind; the
//     interleaving between kinds is NOT deterministic (Queued hops threads).
//   Disconnect + reconnect: reconnect lands at the tail (push_back), the
//     order of the remaining subscribers is unchanged (vector erase).
//
// What we do NOT test: order between two Direct subscribers when connect()
// runs concurrently with emit() from another thread — that's a genuine race
// in the caller, not in the framework.

// Five Direct subscribers → emit → 0,1,2,3,4 in connect order.
void test_connector_direct_invocation_order() {
  FunctionConnector<int> fc;
  std::vector<int> order;
  for (int i = 0; i < 5; ++i) {
    fc.connect<Conn::Direct>([&, i](int) { order.push_back(i); });
  }
  fc(0);
  EXPECT_MSG(order == std::vector<int>({0, 1, 2, 3, 4}), "order = [" + intVecToString(order) + "] (expected [0,1,2,3,4])");
}

// Disconnect a middle subscriber → remaining order preserved.
// Reconnect it → lands at the tail, not back in the middle.
// Disconnect the head → remaining order preserved.
void test_connector_direct_order_after_disconnect_reconnect() {
  FunctionConnector<int> fc;
  std::vector<int> order;

  FunctionConnectionGuard gA = fc.connect<Conn::Direct>([&](int) { order.push_back(0); });
  FunctionConnectionGuard gB = fc.connect<Conn::Direct>([&](int) { order.push_back(1); });
  FunctionConnectionGuard gC = fc.connect<Conn::Direct>([&](int) { order.push_back(2); });
  FunctionConnectionGuard gD = fc.connect<Conn::Direct>([&](int) { order.push_back(3); });
  FunctionConnectionGuard gE = fc.connect<Conn::Direct>([&](int) { order.push_back(4); });

  fc(0);
  EXPECT_MSG(order == std::vector<int>({0, 1, 2, 3, 4}), "initial: [" + intVecToString(order) + "]");

  order.clear();
  gB = {};
  fc(0);
  EXPECT_MSG(order == std::vector<int>({0, 2, 3, 4}), "after disconnect(B): [" + intVecToString(order) + "] (expected [0,2,3,4])");

  order.clear();
  gB = fc.connect<Conn::Direct>([&](int) { order.push_back(1); });
  fc(0);
  EXPECT_MSG(order == std::vector<int>({0, 2, 3, 4, 1}), "reconnect(B) at tail: [" + intVecToString(order) + "] (expected [0,2,3,4,1])");

  order.clear();
  gA = {};
  fc(0);
  EXPECT_MSG(order == std::vector<int>({2, 3, 4, 1}), "after disconnect(A): [" + intVecToString(order) + "] (expected [2,3,4,1])");

  (void)gC;
  (void)gD;
  (void)gE;
}

// Auto policy on the emit thread → Direct path → connect order.
void test_connector_auto_same_thread_order() {
  FunctionConnector<int> fc;
  std::vector<int> order;
  for (int i = 0; i < 5; ++i) {
    fc.connect([&, i](int) { order.push_back(i); });
  }
  fc(0);
  EXPECT_MSG(order == std::vector<int>({0, 1, 2, 3, 4}), "auto same-thread order: [" + intVecToString(order) + "]");
}

// Queued to a single target thread: connect order preserved, including
// across two back-to-back emits (each invokeTask() is FIFO).
void test_connector_queued_invocation_order() {
  Thread target("order-queued");
  target.start();

  FunctionConnector<int> fc;
  std::mutex m;
  std::vector<int> order;
  std::atomic<int> hits {0};

  target.invoke([&]() {
    for (int i = 0; i < 5; ++i) {
      fc.connect<Conn::Queued>([&, i](int) {
        std::lock_guard<std::mutex> l(m);
        order.push_back(i);
        hits.fetch_add(1);
      });
    }
  }, true);

  fc(0);
  fc(0);

  EXPECT(wait_for([&] { return hits.load() == 10; }));
  target.invoke([]() {}, true);  // barrier: no in-flight slots

  std::lock_guard<std::mutex> l(m);
  EXPECT_MSG(order == std::vector<int>({0, 1, 2, 3, 4, 0, 1, 2, 3, 4}), "queued order, two emits: [" + intVecToString(order) +
                                                                            "] "
                                                                            "(expected [0,1,2,3,4,0,1,2,3,4])");
}

// Sync to a target thread: invoke(..., true) blocks the emitter per slot,
// so the next slot in _il cannot start before the previous one returns.
void test_connector_sync_invocation_order() {
  Thread target("order-sync");
  target.start();

  FunctionConnector<int> fc;
  std::mutex m;
  std::vector<int> order;

  target.invoke([&]() {
    for (int i = 0; i < 5; ++i) {
      fc.connect<Conn::Sync>([&, i](int) {
        std::lock_guard<std::mutex> l(m);
        order.push_back(i);
      });
    }
  }, true);

  fc(0);  // blocks until all 5 slots completed

  std::lock_guard<std::mutex> l(m);
  EXPECT_MSG(order == std::vector<int>({0, 1, 2, 3, 4}), "sync order: [" + intVecToString(order) + "]");
}

// Mixed Direct + Queued: order preserved within each kind; cross-kind
// interleaving is not deterministic (Queued hops to `target`). We assert
// only the intra-kind order plus completion of all Queued slots.
void test_connector_mixed_direct_queued_order() {
  Thread target("order-mixed");
  target.start();

  FunctionConnector<int> fc;
  std::mutex m;
  std::vector<int> directOrder;
  std::vector<int> queuedOrder;
  std::atomic<int> queuedHits {0};

  // Slots 0, 2, 4 are Direct; slots 1, 3 are Queued. Connect order:
  // 0(D), 1(Q), 2(D), 3(Q), 4(D).
  fc.connect<Conn::Direct>([&](int) {
    std::lock_guard<std::mutex> l(m);
    directOrder.push_back(0);
  });
  target.invoke([&]() {
    fc.connect<Conn::Queued>([&](int) {
      std::lock_guard<std::mutex> l(m);
      queuedOrder.push_back(1);
      queuedHits.fetch_add(1);
    });
  }, true);
  fc.connect<Conn::Direct>([&](int) {
    std::lock_guard<std::mutex> l(m);
    directOrder.push_back(2);
  });
  target.invoke([&]() {
    fc.connect<Conn::Queued>([&](int) {
      std::lock_guard<std::mutex> l(m);
      queuedOrder.push_back(3);
      queuedHits.fetch_add(1);
    });
  }, true);
  fc.connect<Conn::Direct>([&](int) {
    std::lock_guard<std::mutex> l(m);
    directOrder.push_back(4);
  });

  fc(0);

  EXPECT(wait_for([&] { return queuedHits.load() == 2; }));
  target.invoke([]() {}, true);

  std::lock_guard<std::mutex> l(m);
  EXPECT_MSG(directOrder == std::vector<int>({0, 2, 4}), "direct order: [" + intVecToString(directOrder) + "] (expected [0,2,4])");
  EXPECT_MSG(queuedOrder == std::vector<int>({1, 3}), "queued order: [" + intVecToString(queuedOrder) + "] (expected [1,3])");
}

// ============================================================================
// Group B. AbstractThread
// ============================================================================

void test_thread_waits_for_running_task() {
  std::atomic<bool> taskFinished {false};
  {
    std::atomic<bool> taskStarted {false};
    Thread t("probe");
    t.start();
    t.invoke([&]() {
      taskStarted = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      taskFinished = true;
    });
    while (!taskStarted.load()) std::this_thread::yield();
  }
  EXPECT(taskFinished.load());
}

void test_thread_invoke_copy_move_counts() {
  TSTMeter meter;
  {
    Thread worker("invoke-probe");
    worker.start();

    TST cap {30};
    auto lvalLambda = [cap]() { (void)cap.val; };

    const int c0 = TST::copies_.load();
    const int m0 = TST::moves_.load();
    worker.invoke(lvalLambda);
    worker.invoke([]() {}, true);
    EXPECT_MSG(TST::copies_.load() - c0 == 1, "invoke(lvalue) copies=" + std::to_string(TST::copies_.load() - c0) + " (expected 1)");
    EXPECT_MSG(TST::moves_.load() - m0 == 0, "invoke(lvalue) moves=" + std::to_string(TST::moves_.load() - m0) + " (expected 0)");

    const int c1 = TST::copies_.load();
    const int m1 = TST::moves_.load();
    worker.invoke([cap = TST {40}]() { (void)cap.val; });
    worker.invoke([]() {}, true);
    EXPECT_MSG(TST::copies_.load() - c1 == 0, "invoke(rvalue) copies=" + std::to_string(TST::copies_.load() - c1) + " (expected 0)");
    EXPECT_MSG(TST::moves_.load() - m1 == 1, "invoke(rvalue) moves=" + std::to_string(TST::moves_.load() - m1) + " (expected 1)");

    // Sync invoke(f, true): must perform 0 copies and 0 moves (invoked in-place on target thread)
    const int c2 = TST::copies_.load();
    const int m2 = TST::moves_.load();
    worker.invoke(lvalLambda, true);
    EXPECT_MSG(TST::copies_.load() - c2 == 0, "invoke(lvalue, sync=true) copies=" + std::to_string(TST::copies_.load() - c2) + " (expected 0)");
    EXPECT_MSG(TST::moves_.load() - m2 == 0, "invoke(lvalue, sync=true) moves=" + std::to_string(TST::moves_.load() - m2) + " (expected 0)");

    worker.quit();
    worker.waitFinished();
  }
  EXPECT(meter.liveDelta() == 0);
}

// ============================================================================
// Group B'. AbstractThread timer & destructor edge cases
// ============================================================================
//
// These tests pin the semantics of two paths:
//
//   removeTimer()
//     - state <  Finished  : deleter queued (invokeTask returns true)
//     - state >= Finished  : synchronous fallback delete (invokeTask false)
//       This path is safe because timer tasks only run from process_timers(),
//       which is already done once state >= Finished.
//
//   ~AbstractThread() drain (post-fix)
//     - Take pending tasks (swap into process_tasks_), set the Destroying
//       flag, then run the tasks once, with loop primitives (io_uring
//       ring, epoll_fd, wake_fd) still alive.
//     - No lock is needed: the destructor's caller guarantees exclusive
//       ownership. The invariant we rely on is purely ordering — the flag
//       must be set before process_tasks() so invokeTask() from within a
//       drain task is rejected.
//
// Covered scenarios (mirror example/misc/main.cpp A–F):
//   A/B  removeTimer from own operator() (direct call + via callback)
//   C    removeTimer after thread is Finished (synchronous fallback)
//   D    removeTimer from a foreign thread while the timer fires
//   E    removeTimer from a foreign thread while operator() is blocked
//   F1   ~Thread with pending timers (started + finished)
//   F2   ~Thread with pending timers + pending task (never-started)
//   F2b  ~Thread where a pending task spawns another during drain
//        (spawned task is rejected by invokeTask() because state is
//        Destroying; the caller must delete the rejected task.
// ---------------------------------------------------------------------------

void test_timer_remove_from_own_task() {
  // A + B: the timer task removes itself — either by calling removeTimer()
  // directly, or from a callback it invokes. state == Running in both cases,
  // so the deleter is queued and the task survives its own tail; if the
  // fix ever regresses to a synchronous delete, `afterRemoveRan` would be a
  // UAF write that ASAN catches immediately.
  for (int viaCallback = 0; viaCallback < 2; ++viaCallback) {
    Thread thread(viaCallback ? "timer-via-cb" : "timer-self");
    thread.start();

    std::atomic<bool> started {false};
    std::atomic<bool> afterRemoveRan {false};
    std::atomic<int> fires {0};

    struct Task : AbstractThread::AbstractTask {
      AbstractThread *th = nullptr;
      std::atomic<bool> *started = nullptr;
      std::atomic<bool> *afterRemove = nullptr;
      std::atomic<int> *fires = nullptr;
      std::function<void()> onFire;
      int id = -1;
      void operator()() override {
        (*fires)++;
        started->store(true);
        if (onFire) onFire();
        else th->removeTimer(id);
        afterRemove->store(true);  // UAF here if removeTimer deleted us
      }
    };
    auto *task = new Task;
    task->th = &thread;
    task->started = &started;
    task->afterRemove = &afterRemoveRan;
    task->fires = &fires;
    if (viaCallback) task->onFire = [task, &thread]() { thread.removeTimer(task->id); };

    thread.invoke([&thread, task]() { task->id = thread.appendTimer(5, task); }, true);

    EXPECT(wait_for([&] { return started.load(); }));
    EXPECT(wait_for([&] { return afterRemoveRan.load(); }));
    EXPECT(fires.load() == 1);

    thread.quit();
    thread.waitFinished();
  }
}

void test_timer_remove_after_finished() {
  // C: removeTimer() on a fully-finished thread hits the synchronous
  // fallback in removeTimer (invokeTask returns false because state >=
  // Finished). Deleting a pending timer task synchronously is safe here
  // because timer tasks run only from process_timers(), already drained.
  auto *thread = new Thread("timer-fallback");
  thread->start();

  std::atomic<bool> timerFired {false};
  int tid = -1;

  thread->invoke([thread, &tid, &timerFired]() {
    struct Task : AbstractThread::AbstractTask {
      std::atomic<bool> *fired;
      void operator()() override { fired->store(true); }
    };
    auto *t = new Task;
    t->fired = &timerFired;
    tid = thread->appendTimer(60000, t);
  }, true);
  EXPECT(tid >= 0);
  EXPECT(!timerFired.load());

  thread->quit();
  thread->waitFinished();

  // Must not crash / leak; internally exercises the fallback delete.
  thread->removeTimer(tid);
  delete thread;
  EXPECT(!timerFired.load());
}

void test_timer_remove_while_foreign_fire() {
  // D: foreign-thread removeTimer racing with timer fires. Re-arm cycles
  // exercise private_.timers under the mutex; TSAN must stay clean.
  Thread thread("timer-race");
  thread.start();

  std::atomic<int> fires {0};
  std::atomic<int> currentId {-1};

  struct Task : AbstractThread::AbstractTask {
    std::atomic<int> *fired;
    void operator()() override { (*fired)++; }
  };
  auto arm = [&]() {
    auto *t = new Task;
    t->fired = &fires;
    thread.invoke([&thread, t, &currentId]() { currentId = thread.appendTimer(1, t); }, true);
  };

  arm();
  EXPECT(wait_for([&] { return fires.load() > 0; }, 500));

  for (int i = 0; i < 5; ++i) {
    int id = currentId.exchange(-1);
    if (id >= 0) thread.removeTimer(id);
    std::this_thread::yield();
    if (i < 4) {
      arm();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  // Leave one pending timer alive so ~Thread exercises timer cleanup.
  arm();
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  EXPECT(fires.load() >= 1);

  thread.quit();
  thread.waitFinished();
}

void test_timer_remove_while_task_blocked() {
  // E: foreign-thread removeTimer while operator() is blocked in sleep.
  // The task must survive until its operator() returns; the deleter runs
  // afterwards (mirrors AddressResolver::ares_cancel).
  Thread thread("timer-blocked");
  thread.start();

  std::atomic<bool> started {false};
  std::atomic<bool> completed {false};
  std::atomic<int> timerId {-1};

  struct Task : AbstractThread::AbstractTask {
    std::atomic<bool> *startedPtr;
    std::atomic<bool> *completedPtr;
    void operator()() override {
      startedPtr->store(true);
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      completedPtr->store(true);  // UAF here if removeTimer deleted us
    }
  };
  auto *task = new Task;
  task->startedPtr = &started;
  task->completedPtr = &completed;

  thread.invoke([&thread, task, &timerId]() { timerId = thread.appendTimer(1, task); }, true);
  EXPECT(timerId.load() >= 0);
  EXPECT(wait_for([&] { return started.load(); }));

  // Foreign-thread removal while task is in sleep.
  thread.removeTimer(timerId.load());

  EXPECT(wait_for([&] { return completed.load(); }));

  thread.quit();
  thread.waitFinished();
}

void test_destructor_with_pending_timers() {
  // F1: started + finished thread, 2 pending (never-fired) timers.
  // exec() final already drained private_.tasks; ~AbstractThread sees only
  // timers and deletes them. No fire, no crash, no leak.
  auto *thread = new Thread("dtor-timers");
  thread->start();

  std::atomic<int> fires {0};
  struct Task : AbstractThread::AbstractTask {
    std::atomic<int> *fired;
    void operator()() override { (*fired)++; }
  };
  thread->invoke([thread, &fires]() {
    for (int i = 0; i < 2; ++i) {
      auto *t = new Task;
      t->fired = &fires;
      thread->appendTimer(60000, t);
    }
  }, true);

  thread->quit();
  thread->waitFinished();
  EXPECT(fires.load() == 0);

  delete thread;  // ~AbstractThread deletes both pending timers
  EXPECT(fires.load() == 0);
}

void test_destructor_with_pending_task_and_timers() {
  // F2: never-started thread with 1 pending task + 2 pending timers.
  // ~AbstractThread's single swap+process_tasks() runs the pending task;
  // timers are deleted afterward (order: tasks first, timers second).
  // Verifies the drain contract on the "happy path".
  auto *thread = new Thread("dtor-pending");

  std::atomic<bool> taskRan {false};
  std::atomic<int> fires {0};

  struct PendingTask : AbstractThread::AbstractTask {
    std::atomic<bool> *ran;
    void operator()() override { ran->store(true); }
  };
  auto *p = new PendingTask;
  p->ran = &taskRan;
  EXPECT(thread->invokeTask(p));  // state == None -> succeeds

  struct TimerTask : AbstractThread::AbstractTask {
    std::atomic<int> *fired;
    void operator()() override { (*fired)++; }
  };
  for (int i = 0; i < 2; ++i) {
    auto *t = new TimerTask;
    t->fired = &fires;
    thread->appendTimer(60000, t);
  }

  delete thread;  // drain task; delete timers

  EXPECT(taskRan.load());
  EXPECT(fires.load() == 0);
}

void test_destructor_rejects_invoke_during_drain() {
  // F2b: never-started thread, pending task1 which schedules task2 via
  // invokeTask() from within operator(). ~AbstractThread sets the
  // Destroying flag before running pending tasks (after the drain swap,
  // but before process_tasks()), so task2 is rejected at the invokeTask()
  // boundary and never enters private_.tasks — invokeTask() returns false,
  // ownership stays with the caller. Task1::operator() below deletes task2
  // on rejection (matching the contract of AbstractThread::invoke()).
  //
  // This guards against:
  //   - a regression where Destroying is missing or set after the drain
  //     (task2 would land in private_.tasks and leak — EXPECT_MSG below
  //     fails; under an ASan build LSan additionally reports the allocation)
  //   - an unbounded destructor loop if a chain of self-spawning tasks
  //     were ever involved (state check short-circuits).
  //
  // No error line is expected from ~AbstractThread here. If one appears,
  // it means the Destroying flag is set too late — treat that as the bug,
  // not as an expected output.
  auto *thread = new Thread("dtor-spawn");

  std::atomic<bool> task1Ran {false};
  std::atomic<bool> task2Ran {false};

  struct Task2 : AbstractThread::AbstractTask {
    std::atomic<bool> *ran;
    void operator()() override { ran->store(true); }
  };
  auto *t2 = new Task2;
  t2->ran = &task2Ran;

  struct Task1 : AbstractThread::AbstractTask {
    AbstractThread *th;
    std::atomic<bool> *ran;
    AbstractThread::AbstractTask *next;
    void operator()() override {
      ran->store(true);
      // invokeTask() returns false during Destroying: ownership stays with
      // us, so we must delete the rejected task. On regression (r == true)
      // do NOT delete — invokeTask claimed ownership and a double-free here
      // would mask the real failure; that path leaks, and LSan (under ASAN)
      // reports the exact allocation, pointing at the missing/delayed
      // Destroying flag.
      bool r = th->invokeTask(next);
      EXPECT_MSG(!r, "invokeTask from within ~AbstractThread drain must not succeed (destroying)");
      if (!r) delete next;
    }
  };
  auto *t1 = new Task1;
  t1->th = thread;
  t1->ran = &task1Ran;
  t1->next = t2;
  EXPECT(thread->invokeTask(t1));

  delete thread;  // drain -> task1 runs -> task2 rejected by invokeTask

  EXPECT_MSG(task1Ran.load(), "task1 must run (single-pass drain by ~AbstractThread)");
  EXPECT_MSG(!task2Ran.load(), "task2 must NOT run (rejected by invokeTask during Destroying)");
}

// ============================================================================
// Group D. AbstractSocket HUP/ERR classification
// ============================================================================

struct Trace {
  std::vector<int> states;
  std::vector<int> errors;
  std::vector<std::string> strings;
  bool sawConnected = false;
  bool sawActive = false;
  bool sawRefused = false;
  bool sawClosed = false;
  bool reachedUnconnected = false;

  void record(int state, int err, const std::string &es) {
    states.push_back(state);
    errors.push_back(err);
    strings.push_back(es);
    if (state == AbstractSocket::Connected) sawConnected = true;
    if (state == AbstractSocket::Active) sawActive = true;
    if (err == AbstractSocket::Refused) sawRefused = true;
    if (err == AbstractSocket::Closed) sawClosed = true;
    if (state == AbstractSocket::Unconnected) reachedUnconnected = true;
  }

  std::string dump() const {
    std::string r;
    for (size_t i = 0; i < states.size(); ++i) {
      if (i) r += " -> ";
      r += std::to_string(states[i]) + "/" + std::to_string(errors[i]);
      if (!strings[i].empty()) r += "(\"" + strings[i] + "\")";
    }
    return r;
  }
};

class ProbeSocket : public AbstractSocket {
public:
  Trace trace;
  int fd() const { return fd_; }
  State st() const { return state_; }
  void stateEvent() override {
    trace.record(state_, error(), errorString());
    lsDebug() << LogStream::Color::Cyan << "state=" << static_cast<int>(state_) << "error=" << static_cast<int>(error()) << "msg=" << errorString();
  }
};
#ifndef _WIN32
int rawListen(int &out_fd) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in sa {};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = 0;
  if (::bind(fd, (sockaddr *)&sa, sizeof(sa)) < 0) {
    ::close(fd);
    return -1;
  }
  if (::listen(fd, 1) < 0) {
    ::close(fd);
    return -1;
  }
  socklen_t len = sizeof(sa);
  if (::getsockname(fd, (sockaddr *)&sa, &len) < 0) {
    ::close(fd);
    return -1;
  }
  out_fd = fd;
  return ntohs(sa.sin_port);
}

int pickClosedPort() {
  int fd = -1;
  int p = rawListen(fd);
  if (p < 0) return -1;
  ::close(fd);
  return p;
}

int rawAccept(int listen_fd, int timeout_ms) {
  pollfd pfd {listen_fd, POLLIN, 0};
  if (::poll(&pfd, 1, timeout_ms) <= 0) return -1;
  sockaddr_in sa {};
  socklen_t len = sizeof(sa);
  return ::accept(listen_fd, (sockaddr *)&sa, &len);
}

using Done = std::function<void()>;

void test_connect_refused(Done next) {
  lsNotice() << "=== Test 1: connect() to closed port ===";
  int port = pickClosedPort();
  EXPECT(port > 0);

  auto *s = new ProbeSocket();
  s->connect("127.0.0.1", port);

  Timer::single(50, [s, next]() {
    lsNotice() << "  trace: " << s->trace.dump();
    EXPECT(!s->trace.sawConnected);
    EXPECT(s->trace.sawRefused);
    EXPECT(!s->trace.sawClosed);
    EXPECT(s->trace.reachedUnconnected);
    delete s;
    next();
  });
}

void test_graceful_close(Done next) {
  lsNotice() << "=== Test 2: graceful FIN from Active ===";
  int listen_fd = -1;
  int port = rawListen(listen_fd);
  EXPECT(port > 0);

  auto *s = new ProbeSocket();
  s->connect("127.0.0.1", port);

  Timer::single(50, [s, listen_fd, next]() {
    int client_fd = rawAccept(listen_fd, 200);
    EXPECT(client_fd >= 0);
    EXPECT(s->trace.sawActive);

    ::close(client_fd);
    ::close(listen_fd);

    Timer::single(50, [s, next]() {
      lsNotice() << "  trace: " << s->trace.dump();
      EXPECT(!s->trace.sawRefused);
      EXPECT(s->trace.sawClosed);
      delete s;
      next();
    });
  });
}

void test_rst_close(Done next) {
  lsNotice() << "=== Test 3: RST from Active ===";
  int listen_fd = -1;
  int port = rawListen(listen_fd);
  EXPECT(port > 0);

  auto *s = new ProbeSocket();
  s->connect("127.0.0.1", port);

  Timer::single(50, [s, listen_fd, next]() {
    int client_fd = rawAccept(listen_fd, 200);
    EXPECT(client_fd >= 0);
    EXPECT(s->trace.sawActive);

    linger lg {1, 0};
    ::setsockopt(client_fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    ::close(client_fd);
    ::close(listen_fd);

    Timer::single(50, [s, next]() {
      lsNotice() << "  trace: " << s->trace.dump();
      EXPECT(!s->trace.sawRefused);
      EXPECT(s->trace.sawClosed);
      delete s;
      next();
    });
  });
}

// ---------------------------------------------------------------------------
// Group D' — fd_ == -1 window and stale cqe after close
// ---------------------------------------------------------------------------
//
// 1. fd_ must be set synchronously inside connect().
//    Without the fix, changeDescriptor runs via thread_->invoke(), so fd_
//    stays -1 until the event loop runs. close() right after connect()
//    early-returns (if (fd_ == -1) return;) and the OS descriptor leaks
//    until ~AbstractSocket.
//
// 2. Two sockets with fd_ == -1 in the same thread. sockets_ is sorted by
//    (fd_, pointer) via Thread::Compare; the pointer tie-breaker is unique,
//    so lower_bound(this) returns the exact position of `this` even when
//    several sockets share fd_ == -1. close() on one socket must not disturb
//    the other's fd_ and must not double-delete in ~Thread (which would
//    happen if lower_bound could return a neighbouring socket instead).
//
// 3. Stale poll cqe after close() must not call the task.
//    close() -> removePollDescriptor() -> io_uring_prep_cancel. If the
//    poll already fired, its cqe arrives with _d->fd == -1. Without the
//    guard in exec(), the task runs against a socket whose lifetime may
//    have ended (UAF), or (if still alive) hits WDA_EMPTY ->
//    modifyPollDescriptor(-1) -> "not found".

// fd_ is valid immediately after connect(), and close() right after
// connect() actually closes. No event loop tick required.
void test_connect_fd_synchronous() {
  int listen_fd = -1;
  int port = rawListen(listen_fd);
  EXPECT(port > 0);

  auto *s = new ProbeSocket();
  s->connect("127.0.0.1", port);

  EXPECT_MSG(s->fd() >= 0, "fd_ = " + std::to_string(s->fd()) + " right after connect() (deferred changeDescriptor bug)");

  s->close();
  EXPECT_MSG(s->fd() == -1, "fd_ = " + std::to_string(s->fd()) + " right after close() (early-return on fd_ == -1)");
  EXPECT_MSG(s->st() == AbstractSocket::Unconnected, "state_ = " + std::to_string((int)s->st()) + " right after close() (expected Unconnected)");

  delete s;
  ::close(listen_fd);
}

// Two sockets with fd_ == -1 in the same thread. changeDescriptor must
// locate `this` via std::find. With lower_bound(Thread::Compare), both
// sockets sort by pointer, and the wrong one can be erased - corrupting
// sockets_ and leading to double-delete in ~Thread.
void test_two_sockets_fd_sorting() {
  int lfd1 = -1;
  int lfd2 = -1;
  int port1 = rawListen(lfd1);
  int port2 = rawListen(lfd2);
  EXPECT(port1 > 0 && port2 > 0);

  auto *s1 = new ProbeSocket();
  auto *s2 = new ProbeSocket();

  // Reverse order: s2 enters the vector first, both at fd_ == -1.
  s2->connect("127.0.0.1", port2);
  s1->connect("127.0.0.1", port1);

  EXPECT_MSG(s1->fd() >= 0, "s1 fd_ = " + std::to_string(s1->fd()));
  EXPECT_MSG(s2->fd() >= 0, "s2 fd_ = " + std::to_string(s2->fd()));
  EXPECT_MSG(s1->fd() != s2->fd(), "s1 and s2 share fd_ = " + std::to_string(s1->fd()));

  int s2_fd = s2->fd();
  s1->close();
  EXPECT_MSG(s1->fd() == -1, "s1 fd_ = " + std::to_string(s1->fd()) + " after close");
  EXPECT_MSG(s2->fd() == s2_fd, "s2 fd_ = " + std::to_string(s2->fd()) + " changed unexpectedly (was " + std::to_string(s2_fd) + ")");

  s2->close();
  delete s1;
  delete s2;
  ::close(lfd1);
  ::close(lfd2);
}

// Stale poll cqe after close(): the task must not run.
// Runs inside the existing MainThread::exec() chain, so the loop is
// already ticking. connect() submits a poll via io_uring; close()
// cancels it. If the poll already fired, its cqe arrives with _d->fd = -1
// - the guard in exec() must drop it without calling the task. If the
// task ever runs, it hits WDA_EMPTY -> modifyPollDescriptor(-1) ->
// "modify poll descriptor: -1 not found", and (under ASan) may UAF if
// the socket has since been destroyed.
void test_stale_cqe_after_close(Done next) {
  int listen_fd = -1;
  int port = rawListen(listen_fd);
  EXPECT(port > 0);

  auto *s = new ProbeSocket();
  s->connect("127.0.0.1", port);
  EXPECT(s->fd() >= 0);

  s->close();
  EXPECT(s->fd() == -1);
  EXPECT(s->st() == AbstractSocket::Unconnected);

  // Let the event loop tick: any in-flight cqe for the cancelled poll
  // is delivered here. The task must not be invoked.
  Timer::single(50, [s, listen_fd, next]() {
    EXPECT_MSG(s->st() == AbstractSocket::Unconnected, "state_ = " + std::to_string((int)s->st()) + " after event loop tick (stale cqe reached the task?)");
    delete s;
    ::close(listen_fd);
    next();
  });
}
#endif

// ============================================================================
// Group E. AbstractThread::Waiter
// ============================================================================

void test_waiter_complete_from_same_thread() {
  Thread t("waiter-basic");
  t.start();

  std::atomic<bool> timerFired {false};
  std::atomic<bool> waitReturned {false};

  t.invoke([&]() {
    Thread::Waiter w;
    Timer::single(30, [&w, &timerFired]() {
      timerFired = true;
      w.complete();
    });
    w.wait();
    waitReturned = true;
  }, true);

  EXPECT(timerFired.load());
  EXPECT(waitReturned.load());
}

void test_waiter_nested() {
  Thread t("waiter-nested");
  t.start();

  std::atomic<int> done {0};
  t.invoke([&]() {
    Thread::Waiter w1;
    Thread::Waiter w2;
    Timer::single(20, [&w1]() { w1.complete(); });
    Timer::single(40, [&w2]() { w2.complete(); });
    w1.wait();
    ++done;
    w2.wait();
    ++done;
  }, true);

  EXPECT(done.load() == 2);
}

// complete() routed through the target thread's event loop is the supported
// cross-thread pattern: the caller does not touch Waiter state directly.
void test_waiter_complete_via_invoke() {
  Thread t("waiter-via-invoke");
  t.start();

  std::atomic<Thread::Waiter *> waiterPtr {nullptr};
  std::atomic<bool> waitReturned {false};

  t.invoke([&]() {
    Thread::Waiter w;
    waiterPtr = &w;
    w.wait();
    waiterPtr = nullptr;
    waitReturned = true;
  });

  EXPECT(wait_for([&] { return waiterPtr.load() != nullptr; }, 250));

  // Supported pattern: dispatch complete() into the target thread.
  t.invoke([&]() { waiterPtr.load()->complete(); });

  EXPECT(wait_for([&] { return waitReturned.load(); }, 500));
}

void test_waiter_quit_from_nested_exec_nested_count() {
  AsyncFw::Thread thread("WaiterQuitTest");

  bool _error = false;
  AsyncFw::Thread::Waiter _w1;
  AsyncFw::Thread::Waiter _w2;
  thread.started.connect([&_w1, &_w2, &thread, &_error]() {
    AsyncFw::Timer::single(1000, [&thread, &_error]() {
      _error = true;
      lsError() << "timeout";
      thread.quit();
    });
    AsyncFw::Timer::single(50, [&thread]() { thread.quit(); });
    AsyncFw::Timer::single(500, [&_w1, &_w2]() {
      _w1.complete();
      _w2.complete();
    });
    AsyncFw::Thread::current()->invoke([&_w1]() {
      lsInfo() << "start wait 1";
      _w1.wait();
      lsInfo() << "end wait 1";
    });
    AsyncFw::Thread::current()->invoke([&_w2]() {
      lsInfo() << "start wait 2";
      _w2.wait();
      lsInfo() << "end wait 2";
    });
  });

  lsNotice() << "start";
  thread.start();
  thread.waitFinished();
  lsNotice() << "end";

  EXPECT(!_error);
}

}  // namespace

// ============================================================================
// main
// ============================================================================

int main(int, char **) {
  // All groups run inside a dedicated AsyncFw::Thread ("Core-test"), not on
  // Main, because core tests no longer depend on MainThread (Group C moved to
  // test/main.cpp). The invoke is deliberately async (no sync=true): the
  // lambda schedules Group D's async chain via Timer::single and returns;
  // tst_thread.quit() is called from the last chain callback, and
  // waitFinished() below blocks main until exec() actually drains.
  //
  // Order note: async invoke() is safe before start() — the task sits in
  // private_.tasks until exec() picks it up after start(). A sync invoke
  // (sync=true) would deadlock on finished.wait(false) because exec() has
  // not started yet.
  Thread tst_thread("Core-test");
  tst_thread.invoke([&tst_thread]() {
    lsNotice() << "set log output";
    LogStream::setCompleted(&log_output);

    // --- Group A: FunctionConnector -------------------------------------
    test_direct_same_thread();
    test_direct_zero_args();
    test_multiple_direct_subscribers();
    test_argument_copy_semantics_direct();
    test_reentrant_direct();
    test_disconnect_during_emit();
    test_guard_raii();
    test_guard_move();
    test_guard_list();
    test_auto_same_thread();
    test_braced_init_list_and_ref_emit();

    // TST — Direct path
    test_tst_direct_single_subscriber_no_move();
    test_tst_direct_multicast_no_move();
    test_tst_direct_lambda_capture_not_mutated();
    test_tst_direct_exact_copy_count_lvalue();
    test_tst_direct_exact_copy_count_prvalue();
    test_tst_direct_exact_count_xvalue();

    // TST — Queued path
    test_tst_queued_cross_thread_per_task_move();
    test_tst_queued_cross_thread_xvalue();
    test_tst_mixed_direct_queued_xvalue();

    // TST — Sync path
    test_tst_sync_cross_thread_no_move();
    test_tst_sync_cross_thread_xvalue();

    // TST — Policies
    test_tst_policy_direct_only_no_move();
    test_tst_policy_queued_only();
    test_tst_policy_sync_only_no_move();

    // TST — Emit from plain std::thread
    test_tst_emit_from_std_thread_direct();
    test_tst_emit_from_std_thread_queued();
    test_tst_emit_from_std_thread_sync();

    // TST — Lambda capture under Queued
    test_tst_queued_lambda_capture_read_inside_subscriber();
    test_tst_direct_and_sync_lambda_capture_counts();

    // TST — Concurrency stress
    test_tst_concurrent_emit_direct_stress();
    test_tst_concurrent_emit_and_connect_stress();
    test_tst_queued_tuple_lifetime_race();

    test_policy_direct_only();
    test_queued_cross_thread();
    test_sync_cross_thread();
    test_queued_deferred_not_inline();
    test_protected_emitter();
    test_independent_connections();
    test_guard_destroy_during_concurrent_emit();
    test_guard_and_connector_concurrent_destroy_asyncfw();

    // --- Group A: Invocation order ------------------------------------
    test_connector_direct_invocation_order();
    test_connector_direct_order_after_disconnect_reconnect();
    test_connector_auto_same_thread_order();
    test_connector_queued_invocation_order();
    test_connector_sync_invocation_order();
    test_connector_mixed_direct_queued_order();

    // --- Group B: AbstractThread ----------------------------------------
    test_thread_waits_for_running_task();
    test_thread_invoke_copy_move_counts();
    // --- Group B: AbstractThread timer & destructor edge cases ---------
    test_timer_remove_from_own_task();
    test_timer_remove_after_finished();
    test_timer_remove_while_foreign_fire();
    test_timer_remove_while_task_blocked();
    test_destructor_with_pending_timers();
    test_destructor_with_pending_task_and_timers();
    test_destructor_rejects_invoke_during_drain();

    // --- Group E: AbstractThread::Waiter ---------------------------------
    test_waiter_complete_from_same_thread();
    test_waiter_nested();
    test_waiter_complete_via_invoke();
    test_waiter_quit_from_nested_exec_nested_count();

#ifndef _WIN32
    // --- Group D: fd_ window and stale cqe -----------------------------
    test_connect_fd_synchronous();
    test_two_sockets_fd_sorting();

    // --- Group D: AbstractSocket HUP/ERR --------------------------------
    test_connect_refused([&tst_thread]() {
      test_graceful_close([&tst_thread]() {
        test_rst_close([&tst_thread]() {
          test_stale_cqe_after_close([&tst_thread]() {
            lsNotice() << "=== AbstractSocket tests done ===";
            tst_thread.quit();
          });
        });
      });
    });
#else
    tst_thread.quit();
#endif
  });

  tst_thread.start();
  tst_thread.waitFinished();

  // --- Report ---------------------------------------------------------
  if (g_failed.load()) {
    lsError() << LogStream::Color::Red << "core: " << g_failed.load() << '/' << g_total.load() << " checks failed";
    return 1;
  }

  int total = g_total.load();
  lsNotice() << "core: " << total << " checks passed";
  return 0;
}
