// Tests-main3: HttpSocket::Request (POST + mimeType + body) & HttpSocket::Response
// (valid fields + malformed responses).

#include <atomic>
#include <cstring>
#include <memory>
#include <string>

#include <AsyncFw/DataArray>
#include <AsyncFw/FunctionConnector>
#include <AsyncFw/HttpServer>
#include <AsyncFw/HttpSocket>
#include <AsyncFw/LogStream>
#include <AsyncFw/Thread>
#include <AsyncFw/Timer>
#include <AsyncFw/Cryptor>
#include <AsyncFw/Task>
#include <AsyncFw/Cache>
#include "main/ListenSocket.h"

using namespace AsyncFw;

struct ForeignPromise {
  struct FinalAwaiter {
    bool await_ready() noexcept { return false; }
    void await_suspend(std::coroutine_handle<>) noexcept {}
    void await_resume() noexcept {}
  };
  void get_return_object() {}
  std::suspend_never initial_suspend() noexcept { return {}; }
  FinalAwaiter final_suspend() noexcept { return {}; }
  void return_void() {}
  void unhandled_exception() {}
};

static_assert(std::is_default_constructible_v<AsyncFw::CoroutineHandle>);
static_assert(std::is_constructible_v<AsyncFw::CoroutineHandle, std::nullptr_t>);
static_assert(std::is_trivially_copyable_v<AsyncFw::CoroutineHandle>);
static_assert(std::equality_comparable<AsyncFw::CoroutineHandle>);
static_assert(std::is_constructible_v<AsyncFw::CoroutineHandle, std::coroutine_handle<AsyncFw::AbstractCoroutineTask::promise_type>>);
static_assert(std::is_constructible_v<AsyncFw::CoroutineHandle, std::coroutine_handle<AsyncFw::CoroutineTask<int>::promise_type>>);
static_assert(std::is_constructible_v<AsyncFw::CoroutineHandle, std::coroutine_handle<AsyncFw::CoroutineTask<void>::promise_type>>);
static_assert(std::is_constructible_v<AsyncFw::CoroutineHandle, std::coroutine_handle<>>);
static_assert(std::is_constructible_v<AsyncFw::CoroutineHandle, std::coroutine_handle<ForeignPromise>>);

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

// ============================================================================
// 1. Unit tests for HttpSocket::Response parsing (valid + malformed inputs)
// ============================================================================
void test_http_response_parsing() {
  lsNotice() << "=== HttpSocket::Response unit parsing ===";

  // 1.1 Valid response with status message, headers (case-insensitive) and body
  {
    const std::string raw =
        "HTTP/1.1 201 Created\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "X-Request-Id: req-42\r\n"
        "Content-Length: 15\r\n"
        "\r\n"
        "{\"created\":true}";

    const HttpSocket::Response resp(raw);
    EXPECT(!resp.fail());
    EXPECT(resp.version() == "1.1");
    EXPECT(resp.statusCode() == HttpSocket::Response::StatusCode::Created);
    EXPECT_MSG(resp.statusMessage() == "Created", "statusMessage='" + resp.statusMessage() + "'");
    EXPECT(resp.mimeType() == "application/json; charset=utf-8");
    EXPECT(resp.headerItemValue("x-request-id") == "req-42");
    EXPECT(resp.headerItemValue("X-REQUEST-ID") == "req-42");
    EXPECT(resp.headerItemValue("X-Missing").empty());
    EXPECT(resp.content() == DataArray("{\"created\":true}"));
  }

  // 1.2 Multi-word status message and empty body
  {
    const std::string raw =
        "HTTP/1.0 503 Service Unavailable\r\n"
        "Retry-After: 120\r\n"
        "\r\n";

    const HttpSocket::Response resp(raw);
    EXPECT(!resp.fail());
    EXPECT(resp.version() == "1.0");
    EXPECT(resp.statusCode() == HttpSocket::Response::StatusCode::ServiceUnavailable);
    EXPECT_MSG(resp.statusMessage() == "Service Unavailable", "statusMessage='" + resp.statusMessage() + "'");
    EXPECT(resp.headerItemValue("Retry-After") == "120");
    EXPECT(resp.content().empty());
  }

  // 1.3 Status line without reason phrase (RFC 7230 allows empty reason-phrase)
  {
    const std::string raw =
        "HTTP/1.1 204\r\n"
        "X-Empty: 1\r\n"
        "\r\n";

    const HttpSocket::Response resp(raw);
    EXPECT(!resp.fail());
    EXPECT(resp.statusCode() == HttpSocket::Response::StatusCode::NoContent);
    EXPECT_MSG(resp.statusMessage().empty(), "expected empty statusMessage, got '" + resp.statusMessage() + "'");
    EXPECT(resp.headerItemValue("X-Empty") == "1");
  }

  // 1.4 Malformed responses -> fail() == true && statusCode() == Unknown
  const struct {
    const char *label;
    std::string raw;
  } brokenCases[] = {
      {"empty input", ""}, {"missing CRLFCRLF terminator", "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"}, {"not HTTP protocol", "FTP/1.1 200 OK\r\n\r\n"}, {"missing status code", "HTTP/1.1\r\n\r\n"}, {"non-numeric status code", "HTTP/1.1 20A OK\r\n\r\n"}, {"status code below 100", "HTTP/1.1 99 Info\r\n\r\n"}, {"status code above 599", "HTTP/1.1 600 Invalid\r\n\r\n"}, {"header line without colon", "HTTP/1.1 200 OK\r\nBrokenHeaderLine\r\n\r\n"}, {"header line with empty name", "HTTP/1.1 200 OK\r\n: value\r\n\r\n"},
  };

  for (const auto &tc : brokenCases) {
    const HttpSocket::Response resp(tc.raw);
    EXPECT_MSG(resp.fail(), std::string("expected fail() for: ") + tc.label);
    EXPECT_MSG(resp.statusCode() == HttpSocket::Response::StatusCode::Unknown, std::string("expected Unknown statusCode for: ") + tc.label);
  }
}

// ============================================================================
// 2. End-to-end client HttpSocket::Request (POST + mimeType + body)
//    & HttpSocket::Response over TCP with HttpServer
// ============================================================================
void test_http_client_post_roundtrip() {
  lsNotice() << "=== HttpSocket::Request POST & Response end-to-end ===";

  HttpServer server;

  std::atomic<bool> serverSawPost {false};
  std::string serverMime;
  std::string serverCustomHeader;
  std::string serverQueryVal;
  DataArray serverBody;

  const DataArray requestPayload("{\"action\":\"update\",\"count\":7}");
  const DataArray responsePayload("{\"status\":\"accepted\",\"id\":99}");

  server.addRoute("/api/items", HttpServer::Request::Method::Post, [&](const HttpServer::Request &req) {
    serverSawPost = (req.method() == HttpServer::Request::Method::Post);
    serverMime = req.mimeType();
    serverCustomHeader = req.headerItemValue("X-Client-Token");
    serverQueryVal = req.queryItemValue("mode");
    serverBody = req.content();

    HttpServer::Response *resp = req.response();
    resp->setStatusCode(HttpServer::Response::StatusCode::Accepted);
    resp->setMimeType("application/json");
    resp->addHeaderItem("X-Server-Trace: trace-777");
    resp->setContent(responsePayload);
    resp->send();
  });

  const bool listenOk = server.listen(0);
  EXPECT_MSG(listenOk, "HttpServer::listen(0) failed");
  if (!listenOk) return;

  const uint16_t port = server.port();
  EXPECT(port > 0);

  HttpSocket *client = HttpSocket::create();
  AbstractThread::Waiter waiter;
  bool timedOut = false;
  bool gotResponse = false;

  HttpSocket::Response::StatusCode clientStatus = HttpSocket::Response::StatusCode::Unknown;
  std::string clientStatusMsg;
  std::string clientMime;
  std::string clientTraceHeader;
  std::string clientContentLength;
  DataArray clientBody;
  bool clientParseFailed = true;

  FunctionConnectionGuardList guards;

  guards += client->stateChanged.connect<AbstractFunctionConnector::Connection::Direct>([&](AbstractSocket::State state) {
    if (state == AbstractSocket::State::Active) {
      HttpSocket::Request req(HttpSocket::Request::Method::Post, "/api/items?mode=fast");
      req.addHeaderItem("Host: 127.0.0.1");
      req.addHeaderItem("X-Client-Token: secret-xyz");
      req.setMimeType("application/json");
      req.setContent(requestPayload);
      req.send(client);
    } else if (state == AbstractSocket::State::Unconnected) {
      if (waiter.waiting()) waiter.complete();
    }
  });

  guards += client->received.connect<AbstractFunctionConnector::Connection::Direct>([&](const DataArray &raw) {
    HttpSocket::Response resp(raw);
    clientParseFailed = resp.fail();
    clientStatus = resp.statusCode();
    clientStatusMsg = resp.statusMessage();
    clientMime = resp.mimeType();
    clientTraceHeader = resp.headerItemValue("X-Server-Trace");
    clientContentLength = resp.headerItemValue("Content-Length");
    clientBody = resp.content();
    gotResponse = true;
    client->disconnect();
  });

  const int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&]() {
    timedOut = true;
    client->close();
    if (waiter.waiting()) waiter.complete();
  });

  EXPECT(client->connect("127.0.0.1", port));
  waiter.wait();
  AbstractThread::current()->removeTimer(timeoutId);

  guards.clear();
  client->destroy();
  server.close();

  EXPECT_MSG(!timedOut, "HTTP POST roundtrip timed out");
  EXPECT_MSG(serverSawPost.load(), "server did not receive POST request");
  EXPECT_MSG(serverMime == "application/json", "server mimeType='" + serverMime + "'");
  EXPECT_MSG(serverCustomHeader == "secret-xyz", "server X-Client-Token='" + serverCustomHeader + "'");
  EXPECT_MSG(serverQueryVal == "fast", "server query 'mode'='" + serverQueryVal + "'");
  EXPECT_MSG(serverBody == requestPayload, "server body mismatch");

  EXPECT_MSG(gotResponse, "client did not receive response");
  EXPECT_MSG(!clientParseFailed, "client failed to parse server response");
  EXPECT_MSG(clientStatus == HttpSocket::Response::StatusCode::Accepted, "unexpected statusCode=" + std::to_string(static_cast<int>(clientStatus)));
  EXPECT_MSG(clientStatusMsg == "Accepted", "unexpected statusMessage='" + clientStatusMsg + "'");
  EXPECT_MSG(clientMime == "application/json", "unexpected response mimeType='" + clientMime + "'");
  EXPECT_MSG(clientTraceHeader == "trace-777", "unexpected X-Server-Trace='" + clientTraceHeader + "'");
  EXPECT_MSG(clientContentLength == std::to_string(responsePayload.size()), "unexpected Content-Length='" + clientContentLength + "'");
  EXPECT_MSG(clientBody == responsePayload, "response body mismatch");
}

void test_cryptor() {
  lsNotice() << "=== Cryptor (AES-256-GCM) ===";

  const std::string key = "012345678901234567890123456789++";
  const std::string wrongKey = "012345678901234567890123456789--";
  const DataArray plain("Hello, AsyncFw AES-256-GCM!");

  // 1. Standard roundtrip + randomized IV
  {
    DataArray enc1, enc2, dec;
    EXPECT(Cryptor::encrypt(key, plain, enc1));
    EXPECT(Cryptor::encrypt(key, plain, enc2));
    EXPECT(enc1.size() == plain.size() + 16 + 12);
    EXPECT_MSG(enc1 != enc2, "two encryptions of same plaintext must produce different IV/ciphertext");

    EXPECT(Cryptor::decrypt(key, enc1, dec));
    EXPECT(dec == plain);
  }

  // 2. Empty payload roundtrip
  {
    DataArray emptyPlain, enc, dec("stale");
    EXPECT(Cryptor::encrypt(key, emptyPlain, enc));
    EXPECT(enc.size() == 16 + 12);
    EXPECT(Cryptor::decrypt(key, enc, dec));
    EXPECT(dec.empty());
  }

  // 3. In-place aliasing (input view points to output DataArray)
  {
    DataArray buf = plain;
    EXPECT(Cryptor::encrypt(key, buf.view(), buf));
    EXPECT(buf.size() == plain.size() + 16 + 12);
    EXPECT(Cryptor::decrypt(key, buf.view(), buf));
    EXPECT(buf == plain);
  }

  // 4. Authentication & negative cases (output must remain untouched on failure)
  {
    DataArray enc;
    EXPECT(Cryptor::encrypt(key, plain, enc));

    const DataArray sentinel("untouched");
    DataArray out = sentinel;

    // Wrong key
    EXPECT(!Cryptor::decrypt(wrongKey, enc, out));
    EXPECT(out == sentinel);

    // Invalid key length
    EXPECT(!Cryptor::encrypt("short-key", plain, out));
    EXPECT(!Cryptor::decrypt("short-key", enc, out));
    EXPECT(out == sentinel);

    // Truncated input (< tag + iv)
    EXPECT(!Cryptor::decrypt(key, enc.view(0, 27), out));
    EXPECT(out == sentinel);

    // Bit-flip in ciphertext body
    DataArray tamperedBody = enc;
    tamperedBody[0] ^= 0x01;
    EXPECT(!Cryptor::decrypt(key, tamperedBody, out));
    EXPECT(out == sentinel);

    // Bit-flip in GCM tag
    DataArray tamperedTag = enc;
    tamperedTag[plain.size()] ^= 0x80;
    EXPECT(!Cryptor::decrypt(key, tamperedTag, out));
    EXPECT(out == sentinel);

    // Bit-flip in IV
    DataArray tamperedIv = enc;
    tamperedIv.back() ^= 0x01;
    EXPECT(!Cryptor::decrypt(key, tamperedIv, out));
    EXPECT(out == sentinel);
  }
}

// ============================================================================
// 4. Coroutine coInvoke: lifetime of temporary (prvalue) arguments across suspend
// ============================================================================
void test_coroutine_coInvoke_prvalue_lifetime() {
  lsNotice() << "=== Coroutine coInvoke prvalue lifetime ===";

  struct TempPayload {
    std::string data;
    std::atomic<bool> *destroyedFlag;

    TempPayload(std::string s, std::atomic<bool> *flag) : data(std::move(s)), destroyedFlag(flag) {}
    TempPayload(const TempPayload &) = delete;
    TempPayload(TempPayload &&) = delete;
    ~TempPayload() {
      if (destroyedFlag) destroyedFlag->store(true, std::memory_order_release);
      data = "CORRUPTED_MEMORY_0000000000000000";
    }
  };

  Instance<ThreadPool>::create("Main3Pool");

  Thread driver("co-prvalue-driver");
  driver.start();

  std::atomic<bool> dtorCalledBeforeWorker {false};
  std::atomic<bool> destroyed {false};
  std::atomic<std::size_t> observedLen {0};
  std::string observedStr;

  const std::string expectedStr = "This is a long string exceeding SSO buffer to trigger heap allocation!";

  driver.invoke([&]() {
    auto task = [&]() -> CoroutineTask<> {
      std::size_t len = co_await coInvoke([&](const TempPayload &payload) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (destroyed.load(std::memory_order_acquire)) dtorCalledBeforeWorker.store(true, std::memory_order_relaxed);
        observedStr = payload.data;
        return payload.data.size();
      }, TempPayload(expectedStr, &destroyed));

      observedLen.store(len, std::memory_order_relaxed);
    };

    CoroutineTask ct = task();
    ct.wait();
  }, true);

  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();

  EXPECT_MSG(!dtorCalledBeforeWorker.load(), "temporary argument was destroyed before worker finished reading it");
  EXPECT_MSG(destroyed.load(), "temporary argument destructor was never called");
  EXPECT_MSG(observedLen.load() == expectedStr.size(), "unexpected payload length: " + std::to_string(observedLen.load()));
  EXPECT_MSG(observedStr == expectedStr, "payload content corrupted: '" + observedStr + "'");
}

// ============================================================================
// 5. Coroutine exception propagation & nested co_await CoroutineTask
// ============================================================================
void test_coroutine_exceptions_and_nested_await() {
  lsNotice() << "=== Coroutine exception propagation & co_await CoroutineTask ===";

  Instance<ThreadPool>::create("Main3CoroPool");

  Thread driver("co-exc-driver");
  driver.start();

  Thread worker("co-exc-worker");
  worker.start();

  bool caughtInCoroFromPool = false;
  bool caughtInCoroVoid = false;
  bool caughtFromWait = false;
  bool caughtSyncBeforeSuspend = false;
  bool nestedChainOk = false;
  bool caughtNestedSyncException = false;
  bool caughtNestedWorkerException = false;

  std::string msgPool;
  std::string msgVoid;
  std::string msgWait;
  std::string msgSync;
  std::string msgNestedSync;
  std::string msgNestedWorker;

  driver.invoke([&]() {
    // 1. Exception thrown inside coInvoke on ThreadPool and caught inside coroutine
    {
      auto task = [&]() -> CoroutineTask<> {
        try {
          int v = co_await coInvoke([]() -> int { throw std::runtime_error("pool-boom"); });
          (void)v;
        } catch (const std::runtime_error &e) {
          caughtInCoroFromPool = true;
          msgPool = e.what();
        }
      };
      task().wait();
    }

    // 2. Exception thrown inside coInvoke on explicit Thread (void return) and caught inside coroutine
    {
      auto task = [&]() -> CoroutineTask<> {
        try {
          co_await coInvoke(&worker, []() { throw std::logic_error("worker-void-boom"); });
        } catch (const std::logic_error &e) {
          caughtInCoroVoid = true;
          msgVoid = e.what();
        }
      };
      task().wait();
    }

    // 3. Uncaught exception inside coroutine after co_await -> rethrown from CoroutineTask::wait()
    {
      auto task = [&]() -> CoroutineTask<> {
        int base = co_await coInvoke(&worker, []() -> int { return 10; });
        if (base == 10) throw std::runtime_error("uncaught-after-await");
      };
      CoroutineTask ct = task();
      try {
        ct.wait();
      } catch (const std::runtime_error &e) {
        caughtFromWait = true;
        msgWait = e.what();
      }
    }

    // 4. Synchronous exception before first suspension point -> rethrown from CoroutineTask::wait()
    {
      auto task = [&]() -> CoroutineTask<> {
        if (true) throw std::invalid_argument("sync-before-suspend");
        co_await coInvoke([]() {});
      };
      CoroutineTask ct = task();
      try {
        ct.wait();
      } catch (const std::invalid_argument &e) {
        caughtSyncBeforeSuspend = true;
        msgSync = e.what();
      }
    }

    // 5. Nested co_await CoroutineTask chain + exception propagation across nested coroutines
    {
      auto syncChild = [](bool shouldThrow) -> CoroutineTask<> {
        if (shouldThrow) throw std::logic_error("nested-sync-boom");
        co_return;
      };

      auto leafWorker = [&worker](bool shouldThrow) -> CoroutineTask<> {
        int val = co_await coInvoke(&worker, [shouldThrow]() -> int {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          if (shouldThrow) throw std::runtime_error("nested-worker-boom");
          return 42;
        });
        EXPECT(val == 42);
      };

      auto middlePipeline = [&](bool failInWorker) -> CoroutineTask<> {
        co_await syncChild(false);
        co_await leafWorker(failInWorker);
      };

      auto root = [&]() -> CoroutineTask<> {
        // Normal nested chain
        co_await middlePipeline(false);
        nestedChainOk = true;

        // Synchronous child exception caught via co_await
        try {
          co_await syncChild(true);
        } catch (const std::logic_error &e) {
          caughtNestedSyncException = true;
          msgNestedSync = e.what();
        }

        // Uncaught worker exception bubbling through leaf -> middle -> root -> wait()
        co_await middlePipeline(true);
      };

      CoroutineTask ct = root();
      try {
        ct.wait();
      } catch (const std::runtime_error &e) {
        caughtNestedWorkerException = true;
        msgNestedWorker = e.what();
      }
    }
  }, true);

  worker.quit();
  worker.waitFinished();
  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();

  EXPECT_MSG(caughtInCoroFromPool && msgPool == "pool-boom", "failed to catch pool exception in coroutine: '" + msgPool + "'");
  EXPECT_MSG(caughtInCoroVoid && msgVoid == "worker-void-boom", "failed to catch void worker exception in coroutine: '" + msgVoid + "'");
  EXPECT_MSG(caughtFromWait && msgWait == "uncaught-after-await", "failed to rethrow uncaught coroutine exception from wait(): '" + msgWait + "'");
  EXPECT_MSG(caughtSyncBeforeSuspend && msgSync == "sync-before-suspend", "failed to rethrow synchronous coroutine exception from wait(): '" + msgSync + "'");
  EXPECT_MSG(nestedChainOk, "nested co_await CoroutineTask chain did not complete");
  EXPECT_MSG(caughtNestedSyncException && msgNestedSync == "nested-sync-boom", "failed to catch synchronous child coroutine exception: '" + msgNestedSync + "'");
  EXPECT_MSG(caughtNestedWorkerException && msgNestedWorker == "nested-worker-boom", "failed to propagate worker exception through nested CoroutineTask chain: '" + msgNestedWorker + "'");
}

// ============================================================================
// 6. Multi-level CoroutineTask hierarchy: value bubbling, middle recovery,
//    & deep exception propagation (ported from example/misc/main.cpp)
// ============================================================================
void test_coroutine_multilevel_chain() {
  lsNotice() << "=== Coroutine multi-level chain (MiscExample) ===";

  Instance<ThreadPool>::create("Main3MiscChainPool");

  Thread driver("co-chain-driver");
  driver.start();

  int successfulTotal = 0;
  bool successfulCompleted = false;
  int recoveredValue = 0;
  bool caughtDeepException = false;
  bool postThrowCodeExecuted = false;
  std::string caughtMessage;

  driver.invoke([&]() {
    // Level 4 — leaves
    auto fetchDelayed = [](int delayMs, int value) -> CoroutineTask<int> {
      co_await coTimeout(delayMs);
      co_return value;
    };

    auto fetchThatThrows = []() -> CoroutineTask<int> {
      co_await coTimeout(10);
      throw std::runtime_error("leaf failure");
      co_return 0;
    };

    // Level 3 — middle combinators
    auto combine = [&](int a, int b) -> CoroutineTask<int> {
      int va = co_await fetchDelayed(20, a);
      int vb = co_await fetchDelayed(30, b);
      co_return va + vb;
    };

    auto middleWithBug = [&]() -> CoroutineTask<int> {
      int v = co_await fetchThatThrows();
      postThrowCodeExecuted = true;
      co_return v * 2;
    };

    auto middleWithRecovery = [&]() -> CoroutineTask<int> {
      try {
        co_return co_await fetchThatThrows();
      } catch (const std::runtime_error &e) {
        if (std::string_view(e.what()) == "leaf failure") co_return -1;
        throw;
      }
    };

    // Level 2 — chains
    auto successfulChain = [&]() -> CoroutineTask<> {
      int s1 = co_await combine(10, 20);    // 30
      int s2 = co_await combine(100, 200);  // 300
      successfulTotal = s1 + s2;
      successfulCompleted = true;
    };

    auto failingChain = [&]() -> CoroutineTask<> {
      int v = co_await middleWithBug();
      postThrowCodeExecuted = true;
      (void)v;
    };

    // Level 1 — root
    auto rootTask = [&]() -> CoroutineTask<> {
      // 1. Value aggregation bottom-up
      co_await successfulChain();

      // 2. Exception caught and recovered at intermediate level
      recoveredValue = co_await middleWithRecovery();

      // 3. Uncaught exception bubbling through 4 levels to root
      try {
        co_await failingChain();
      } catch (const std::exception &e) {
        caughtDeepException = true;
        caughtMessage = e.what();
      }
    };

    CoroutineTask ct = rootTask();
    ct.wait();
  }, true);

  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();

  EXPECT_MSG(successfulCompleted, "successfulChain did not complete");
  EXPECT_MSG(successfulTotal == 330, "unexpected successfulTotal=" + std::to_string(successfulTotal) + " (expected 330)");
  EXPECT_MSG(recoveredValue == -1, "unexpected recoveredValue=" + std::to_string(recoveredValue) + " (expected -1)");
  EXPECT_MSG(caughtDeepException, "rootTask did not catch exception from 4-level chain");
  EXPECT_MSG(caughtMessage == "leaf failure", "unexpected exception message: '" + caughtMessage + "'");
  EXPECT_MSG(!postThrowCodeExecuted, "code after throwing co_await must not execute");
}

// ============================================================================
// 7. Timer::coTimeout() normal completion & coroutine destruction on ~Timer()
// ============================================================================
void test_timer_coTimeout_and_destroy() {
  lsNotice() << "=== Timer::coTimeout() & destruction while awaiting ===";

  Thread driver("timer-co-driver");
  driver.start();

  bool normalCompleted = false;
  bool destroyedWhileSuspended = false;
  bool resumedAfterTimerDestroy = false;

  driver.invoke([&]() {
    // 1. Normal coTimeout completion
    {
      Timer timer;
      auto task = [&]() -> CoroutineTask<> {
        co_await timer.coTimeout(15);
        normalCompleted = true;
      };
      task().wait();
    }

    // 2. Timer destroyed while coroutine is suspended in co_await timer.coTimeout()
    {
      struct ScopeProbe {
        bool *destroyedFlag;
        ~ScopeProbe() { *destroyedFlag = true; }
      };

      AbstractThread::Waiter waiter;
      auto timer = std::make_unique<Timer>();

      auto task = [&]() -> CoroutineTask<> {
        ScopeProbe probe {&destroyedWhileSuspended};
        co_await timer->coTimeout(60000);
        resumedAfterTimerDestroy = true;
      };

      // Fire-and-forget coroutine (CoroutineTask temporary destroyed immediately;
      // coroutine frame remains owned by the suspended promise until h.destroy())
      task();

      Timer::single(15, [&]() {
        // Destroying Timer emits destroying(), which calls h.destroy() on the
        // suspended coroutine frame and unwinds local variables (ScopeProbe).
        timer.reset();
        waiter.complete();
      });

      waiter.wait();
    }
  }, true);

  driver.quit();
  driver.waitFinished();

  EXPECT_MSG(normalCompleted, "Timer::coTimeout(15) did not complete");
  EXPECT_MSG(destroyedWhileSuspended, "coroutine frame was not destroyed when Timer was destroyed");
  EXPECT_MSG(!resumedAfterTimerDestroy, "coroutine body must not resume after Timer destruction");
}

// ============================================================================
// 8. Coroutine coInvoke: member functions, non-const ref args, void & lambdas
//    (ported from example/CoroutineInvoke/main.cpp)
// ============================================================================
void test_coroutine_coInvoke_member_and_signatures() {
  lsNotice() << "=== Coroutine coInvoke member functions & signatures ===";

  struct WorkerTarget {
    double compute(int v1, double v2) const {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      return v1 + v2 + 10000.0;
    }

    void recordThread(const std::string &tag, std::string *outTag, AbstractThread **outThread) const {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      *outTag = tag;
      *outThread = AbstractThread::current();
    }

    std::string mutateAndReturn(std::string &s) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      s = "-" + s + "-";
      return "***";
    }
  };

  Instance<ThreadPool>::create("Main3CoInvokePool");

  Thread driver("co-invoke-driver");
  driver.start();

  Thread worker("co-invoke-worker");
  worker.start();

  double resPoolMember = 0.0;
  double resThreadMember = 0.0;
  std::string voidPoolTag;
  std::string voidThreadTag;
  AbstractThread *voidPoolThread = nullptr;
  AbstractThread *voidThreadPtr = nullptr;
  std::string mutableArg = "payload";
  std::string resMutateReturn;
  double resPoolLambda = 0.0;
  double resThreadLambda = 0.0;
  double resScopedLambda = 0.0;
  AbstractThread *resumedThread = nullptr;

  driver.invoke([&]() {
    auto task = [&]() -> CoroutineTask<> {
      WorkerTarget target;

      // 1. Const member function returning double (ThreadPool vs explicit Thread)
      resPoolMember = co_await coInvoke(&WorkerTarget::compute, &target, 10, 10.5);
      resThreadMember = co_await coInvoke(&worker, &WorkerTarget::compute, &target, 10, 11.5);

      // 2. Void member function (ThreadPool vs explicit Thread)
      co_await coInvoke(&WorkerTarget::recordThread, &target, std::string {"pool-call"}, &voidPoolTag, &voidPoolThread);
      const std::string threadTag {"thread-call"};
      co_await coInvoke(&worker, &WorkerTarget::recordThread, &target, threadTag, &voidThreadTag, &voidThreadPtr);

      // 3. Non-const member function mutating lvalue reference argument
      resMutateReturn = co_await coInvoke(&worker, &WorkerTarget::mutateAndReturn, &target, mutableArg);

      // 4. Lambdas on ThreadPool & explicit Thread
      resPoolLambda = co_await coInvoke([](double a, double b) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return a + b + 2.5;
      }, 100.5, 15.5);

      resThreadLambda = co_await coInvoke(&worker, [](double a, double b) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return a + b + 3.5;
      }, 100.5, 15.5);

      // 5. Lambda object in inner scope moved into CoroutineInvokeAwait
      {
        auto scopedLambda = [](double a, double b) {
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          return a + b + 30.5;
        };
        resScopedLambda = co_await coInvoke(&worker, scopedLambda, 100.5, 15.5);
      }

      resumedThread = AbstractThread::current();
    };

    task().wait();
  }, true);

  worker.quit();
  worker.waitFinished();
  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();

  EXPECT_MSG(resPoolMember == 10020.5, "unexpected resPoolMember=" + std::to_string(resPoolMember));
  EXPECT_MSG(resThreadMember == 10021.5, "unexpected resThreadMember=" + std::to_string(resThreadMember));
  EXPECT_MSG(voidPoolTag == "pool-call", "unexpected voidPoolTag='" + voidPoolTag + "'");
  EXPECT_MSG(voidPoolThread != nullptr && voidPoolThread != &driver && voidPoolThread != &worker, "pool member did not run on ThreadPool worker");
  EXPECT_MSG(voidThreadTag == "thread-call", "unexpected voidThreadTag='" + voidThreadTag + "'");
  EXPECT_MSG(voidThreadPtr == &worker, "thread member did not run on explicit worker thread");
  EXPECT_MSG(mutableArg == "-payload-", "lvalue ref argument not mutated: '" + mutableArg + "'");
  EXPECT_MSG(resMutateReturn == "***", "unexpected resMutateReturn='" + resMutateReturn + "'");
  EXPECT_MSG(resPoolLambda == 118.5, "unexpected resPoolLambda=" + std::to_string(resPoolLambda));
  EXPECT_MSG(resThreadLambda == 119.5, "unexpected resThreadLambda=" + std::to_string(resThreadLambda));
  EXPECT_MSG(resScopedLambda == 146.5, "unexpected resScopedLambda=" + std::to_string(resScopedLambda));
  EXPECT_MSG(resumedThread == &driver, "coroutine did not resume on driver thread");
}

// ============================================================================
// 9. Polymorphic promise_type with non-zero base offset (regression for UB in
//    std::coroutine_handle<BasePromise>::from_promise)
// ============================================================================
struct PromisePrefix {
  uint64_t guard[4] = {0xDEADBEEFCAFEBABEULL, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL, 0x0123456789ABCDEFULL};
  bool intact() const noexcept { return guard[0] == 0xDEADBEEFCAFEBABEULL && guard[1] == 0x1122334455667788ULL && guard[2] == 0x99AABBCCDDEEFF00ULL && guard[3] == 0x0123456789ABCDEFULL; }
};

struct CustomOffsetTask : public AbstractCoroutineTask {
  struct promise_type : PromisePrefix, AbstractCoroutineTask::promise_type {
    CustomOffsetTask get_return_object() { return CustomOffsetTask(this, std::coroutine_handle<promise_type>::from_promise(*this)); }
    void return_value(int v) { setData(v); }
  };

  using AbstractCoroutineTask::AbstractCoroutineTask;

  int wait() {
    AbstractCoroutineTask::wait();
    return promise->data<int>();
  }

  CoroutineAwait<int> operator co_await() const { return coAwait<int>(); }
};

void test_coroutine_custom_offset_promise() {
  lsNotice() << "=== Coroutine custom promise_type with non-zero base offset ===";

  Instance<ThreadPool>::create("Main3OffsetPromisePool");

  Thread driver("co-offset-driver");
  driver.start();

  bool prefixIntactBeforeAwait = false;
  bool prefixIntactAfterTimeout = false;
  bool prefixIntactAfterInvoke = false;
  bool prefixIntactInNested = false;
  int directResult = 0;
  int nestedResult = 0;
  bool fireAndForgetDestroyed = false;

  driver.invoke([&]() {
    // 1. Direct CustomOffsetTask exercising coTimeout + coInvoke + wait()
    auto leafCustom = [&](int baseVal) -> CustomOffsetTask {
      auto checkPrefix = []() -> CoroutineAwait<bool> {
        return CoroutineAwait<bool>([](CoroutineHandle h) {
          auto *fullPromise = static_cast<CustomOffsetTask::promise_type *>(&h.promise());
          h.promise().setData(fullPromise->intact());
          h.resume();
        });
      };

      prefixIntactBeforeAwait = co_await checkPrefix();

      co_await coTimeout(10);
      prefixIntactAfterTimeout = co_await checkPrefix();

      int computed = co_await coInvoke([baseVal]() { return baseVal + 100; });
      prefixIntactAfterInvoke = co_await checkPrefix();

      co_return computed;
    };

    directResult = leafCustom(23).wait();

    // 2. Standard CoroutineTask awaiting CustomOffsetTask (exercises setContinuation + resume_queued)
    auto outerStandard = [&]() -> CoroutineTask<int> {
      int v = co_await leafCustom(50);
      prefixIntactInNested = prefixIntactAfterInvoke;
      co_return v * 2;
    };

    nestedResult = outerStandard().wait();

    // 3. Fire-and-forget CustomOffsetTask (exercises final_suspend async handle.destroy())
    struct DtorFlag {
      bool *flag;
      ~DtorFlag() { *flag = true; }
    };

    AbstractThread::Waiter waiter;
    auto detachedCustom = [&]() -> CustomOffsetTask {
      DtorFlag dtor {&fireAndForgetDestroyed};
      co_await coTimeout(10);
      Timer::single(10, [&waiter]() { waiter.complete(); });
      co_return 7;
    };

    detachedCustom();
    waiter.wait();
  }, true);

  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();

  EXPECT_MSG(prefixIntactBeforeAwait, "PromisePrefix corrupted before await");
  EXPECT_MSG(prefixIntactAfterTimeout, "PromisePrefix corrupted after coTimeout");
  EXPECT_MSG(prefixIntactAfterInvoke, "PromisePrefix corrupted after coInvoke");
  EXPECT_MSG(prefixIntactInNested, "PromisePrefix corrupted in nested co_await");
  EXPECT_MSG(directResult == 123, "unexpected directResult=" + std::to_string(directResult) + " (expected 123)");
  EXPECT_MSG(nestedResult == 300, "unexpected nestedResult=" + std::to_string(nestedResult) + " (expected 300)");
  EXPECT_MSG(fireAndForgetDestroyed, "detached CustomOffsetTask frame was not destroyed");
}

// ============================================================================
// 10. CoroutineTask<T> co_return value categories & implicit conversions
// ============================================================================
void test_coroutine_return_value_categories() {
  lsNotice() << "=== CoroutineTask<T> co_return lvalue / rvalue / implicit conversions ===";

  struct PairPayload {
    int a;
    int b;
    bool operator==(const PairPayload &) const = default;
  };

  Thread driver("co-ret-val-driver");
  driver.start();

  std::string resLvalue;
  std::string resXvalue;
  std::string resImplicitStr;
  double resImplicitNum = 0.0;
  PairPayload resBraceInit {0, 0};
  std::string resNestedAwaited;

  driver.invoke([&]() {
    // 1. co_return lvalue (must copy into promise without moving-from caller local)
    auto retLvalue = []() -> CoroutineTask<std::string> {
      std::string local = "lvalue-payload-exceeding-sso-buffer";
      co_await coTimeout(5);
      co_return local;
    };

    // 2. co_return xvalue (std::move)
    auto retXvalue = []() -> CoroutineTask<std::string> {
      std::string local = "xvalue-payload-exceeding-sso-buffer";
      co_await coTimeout(5);
      co_return std::move(local);
    };

    // 3. co_return with implicit conversion (const char* -> std::string)
    auto retImplicitString = []() -> CoroutineTask<std::string> {
      co_await coTimeout(5);
      co_return "implicit-cstr-literal";
    };

    // 4. co_return with implicit numeric promotion (int -> double)
    auto retImplicitDouble = []() -> CoroutineTask<double> {
      int v = 42;
      co_return v;
    };

    // 5. co_return with braced-init list ({a, b} -> PairPayload)
    auto retBraceInit = []() -> CoroutineTask<PairPayload> {
      co_await coTimeout(5);
      co_return {10, 20};
    };

    // 6. Nested co_await consuming lvalue & implicit return values
    auto nestedConsumer = [&]() -> CoroutineTask<std::string> {
      std::string s1 = co_await retLvalue();
      std::string s2 = co_await retImplicitString();
      co_return s1 + "|" + s2;
    };

    // 7. co_return non-local lvalue of exact type T (implicit move does NOT apply)
    std::string externalLvalue = "external-lvalue-string";
    auto retNonLocalLvalue = [&externalLvalue]() -> CoroutineTask<std::string> { co_return externalLvalue; };
    std::string resNonLocal = retNonLocalLvalue().wait();
    EXPECT_MSG(resNonLocal == "external-lvalue-string", "unexpected resNonLocal='" + resNonLocal + "'");
    EXPECT_MSG(externalLvalue == "external-lvalue-string", "externalLvalue must not be moved-from");

    resLvalue = retLvalue().wait();
    resXvalue = retXvalue().wait();
    resImplicitStr = retImplicitString().wait();
    resImplicitNum = retImplicitDouble().wait();
    resBraceInit = retBraceInit().wait();
    resNestedAwaited = nestedConsumer().wait();
  }, true);

  driver.quit();
  driver.waitFinished();

  EXPECT_MSG(resLvalue == "lvalue-payload-exceeding-sso-buffer", "unexpected resLvalue='" + resLvalue + "'");
  EXPECT_MSG(resXvalue == "xvalue-payload-exceeding-sso-buffer", "unexpected resXvalue='" + resXvalue + "'");
  EXPECT_MSG(resImplicitStr == "implicit-cstr-literal", "unexpected resImplicitStr='" + resImplicitStr + "'");
  EXPECT_MSG(resImplicitNum == 42.0, "unexpected resImplicitNum=" + std::to_string(resImplicitNum));
  EXPECT_MSG((resBraceInit == PairPayload {10, 20}), "unexpected resBraceInit");
  EXPECT_MSG(resNestedAwaited == "lvalue-payload-exceeding-sso-buffer|implicit-cstr-literal", "unexpected resNestedAwaited='" + resNestedAwaited + "'");
}

// ============================================================================
// 11. CoroutineTask<T> co_return copy/move count verification
// ============================================================================
struct RetProbe {
  static inline std::atomic<int> copies {0};
  static inline std::atomic<int> moves {0};
  static inline std::atomic<int> live {0};

  int val = 0;

  RetProbe(int v = 0) : val(v) { ++live; }
  RetProbe(const RetProbe &o) : val(o.val) {
    ++live;
    ++copies;
  }
  RetProbe(RetProbe &&o) noexcept : val(o.val) {
    o.val = -1;
    ++live;
    ++moves;
  }
  RetProbe &operator=(const RetProbe &o) {
    val = o.val;
    ++copies;
    return *this;
  }
  RetProbe &operator=(RetProbe &&o) noexcept {
    if (this != &o) {
      val = o.val;
      o.val = -1;
      ++moves;
    }
    return *this;
  }
  ~RetProbe() { --live; }
};

void test_coroutine_return_copy_move_counts() {
  lsNotice() << "=== CoroutineTask<T> co_return copy/move counts ===";

  Thread driver("co-ret-probe-driver");
  driver.start();

  driver.invoke([&]() {
    // 1. Non-local lvalue: 1 copy (directly into UniqueAny), 1 move (takeData)
    {
      RetProbe external {10};
      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      auto coro = [&external]() -> CoroutineTask<RetProbe> { co_return external; };
      RetProbe res = coro().wait();
      EXPECT_MSG(res.val == 10, "unexpected res.val=" + std::to_string(res.val));
      EXPECT_MSG(external.val == 10, "external lvalue must not be moved-from");
      EXPECT_MSG(RetProbe::copies.load() - c0 == 1, "lvalue co_return copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 1)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 1, "lvalue co_return moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 1)");
    }

    // 2. Xvalue (std::move): 0 copies, 2 moves (into UniqueAny + takeData)
    {
      RetProbe local {20};
      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      auto coro = [&local]() -> CoroutineTask<RetProbe> { co_return std::move(local); };
      RetProbe res = coro().wait();
      EXPECT_MSG(res.val == 20, "unexpected res.val=" + std::to_string(res.val));
      EXPECT_MSG(local.val == -1, "xvalue source must be moved-from");
      EXPECT_MSG(RetProbe::copies.load() - c0 == 0, "xvalue co_return copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 2, "xvalue co_return moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 2)");
    }

    // 3. Prvalue: 0 copies, 2 moves (materialized prvalue -> UniqueAny + takeData)
    {
      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      auto coro = []() -> CoroutineTask<RetProbe> { co_return RetProbe {30}; };
      RetProbe res = coro().wait();
      EXPECT_MSG(res.val == 30, "unexpected res.val=" + std::to_string(res.val));
      EXPECT_MSG(RetProbe::copies.load() - c0 == 0, "prvalue co_return copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 2, "prvalue co_return moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 2)");
    }

    // 4. Implicit conversion from int: 0 copies, 1 move (constructed directly in UniqueAny + takeData)
    {
      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      auto coro = []() -> CoroutineTask<RetProbe> { co_return 40; };
      RetProbe res = coro().wait();
      EXPECT_MSG(res.val == 40, "unexpected res.val=" + std::to_string(res.val));
      EXPECT_MSG(RetProbe::copies.load() - c0 == 0, "implicit conversion co_return copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 1, "implicit conversion co_return moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 1)");
    }

    // 5. Nested co_await propagation: 0 copies, 4 moves
    {
      auto child = []() -> CoroutineTask<RetProbe> {
        co_await coTimeout(5);
        co_return RetProbe {50};
      };
      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      auto parent = [&]() -> CoroutineTask<RetProbe> { co_return co_await child(); };
      RetProbe res = parent().wait();
      EXPECT_MSG(res.val == 50, "unexpected res.val=" + std::to_string(res.val));
      EXPECT_MSG(RetProbe::copies.load() - c0 == 0, "nested co_await co_return copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 4, "nested co_await co_return moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 4)");
    }
  }, true);

  driver.quit();
  driver.waitFinished();

  EXPECT_MSG(RetProbe::live.load() == 0, "RetProbe leak: live=" + std::to_string(RetProbe::live.load()));
}

void test_deferred_and_threadpool_copy_move_counts() {
  lsNotice() << "=== CoroutineTask::deferred & ThreadPool::async copy/move counts ===";

  Instance<ThreadPool>::create("Main3ProbePool");

  Thread driver("co-deferred-probe-driver");
  driver.start();

  driver.invoke([]() {
    // 1. CoroutineTask<>::deferred with lvalue argument:
    //    creation: 1 copy (into tuple), 1 move (tuple into Function)
    //    total after wait(): 1 copy, 3 moves
    {
      auto makeTask = [](RetProbe p) -> CoroutineTask<int> { co_return p.val; };
      RetProbe arg {10};

      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      auto d = CoroutineTask<>::deferred(makeTask, arg);
      EXPECT_MSG(RetProbe::copies.load() - c0 == 1, "deferred(lvalue) create copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 1)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 1, "deferred(lvalue) create moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 1)");

      int r = d.wait();
      EXPECT(r == 10);
      EXPECT_MSG(RetProbe::copies.load() - c0 == 1, "deferred(lvalue) total copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 1)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 3, "deferred(lvalue) total moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 3)");
    }

    // 2. CoroutineTask<>::deferred with rvalue argument:
    //    creation: 0 copies, 2 moves (into tuple + tuple into Function)
    //    total after wait(): 0 copies, 4 moves
    {
      auto makeTask = [](RetProbe p) -> CoroutineTask<int> { co_return p.val; };

      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      auto d = CoroutineTask<>::deferred(makeTask, RetProbe {20});
      EXPECT_MSG(RetProbe::copies.load() - c0 == 0, "deferred(rvalue) create copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 2, "deferred(rvalue) create moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 2)");

      int r = d.wait();
      EXPECT(r == 20);
      EXPECT_MSG(RetProbe::copies.load() - c0 == 0, "deferred(rvalue) total copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 4, "deferred(rvalue) total moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 4)");
    }

    // 3. ThreadPool::async(f, r) with move-only/non-copy-counted captures and RetProbe return:
    //    0 copies, 8 moves
    {
      AbstractThread::Waiter waiter;
      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      ThreadPool::async([in = RetProbe {50}]() -> RetProbe { return RetProbe {in.val + 1}; }, [&waiter, tag = RetProbe {60}](RetProbe out) {
        EXPECT(tag.val == 60);
        EXPECT(out.val == 51);
        waiter.complete();
      });
      waiter.wait();
      EXPECT_MSG(RetProbe::copies.load() - c0 == 0, "ThreadPool::async(f, r) copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 8, "ThreadPool::async(f, r) moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 8)");
    }

    // 4. ThreadPool::async(f) single-argument overloads (lvalue & rvalue lambda captures)
    {
      AbstractThread *caller = AbstractThread::current();
      AbstractThread::Waiter waiter;
      RetProbe cap {70};
      auto lvalTask = [cap, caller, &waiter]() {
        EXPECT(cap.val == 70);
        caller->invoke([&waiter]() { waiter.complete(); });
      };

      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      ThreadPool::async(lvalTask);
      waiter.wait();
      EXPECT_MSG(RetProbe::copies.load() - c0 == 1, "ThreadPool::async(lvalue) copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 1)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 0, "ThreadPool::async(lvalue) moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 0)");
      EXPECT(cap.val == 70);

      AbstractThread::Waiter waiter2;
      const int c1 = RetProbe::copies.load();
      const int m1 = RetProbe::moves.load();
      ThreadPool::async([cap = RetProbe {80}, caller, &waiter2]() {
        EXPECT(cap.val == 80);
        caller->invoke([&waiter2]() { waiter2.complete(); });
      });
      waiter2.wait();
      EXPECT_MSG(RetProbe::copies.load() - c1 == 0, "ThreadPool::async(rvalue) copies=" + std::to_string(RetProbe::copies.load() - c1) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m1 == 1, "ThreadPool::async(rvalue) moves=" + std::to_string(RetProbe::moves.load() - m1) + " (expected 1)");
    }

    // 5. ThreadPool::async(f, r) with lvalue lambdas & void return
    {
      AbstractThread::Waiter waiter;
      RetProbe capF {90};
      RetProbe capR {95};
      auto lvalF = [capF]() { EXPECT(capF.val == 90); };
      auto lvalR = [capR, &waiter]() {
        EXPECT(capR.val == 95);
        waiter.complete();
      };

      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      ThreadPool::async(lvalF, lvalR);
      waiter.wait();
      // 2 copies (lvalF + lvalR into outer lambda) + 4 moves (outer lambda -> Function, result -> inner lambda -> Function)
      EXPECT_MSG(RetProbe::copies.load() - c0 == 2, "ThreadPool::async(lvalF, lvalR) copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 2)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 4, "ThreadPool::async(lvalF, lvalR) moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 4)");
      EXPECT(capF.val == 90 && capR.val == 95);
    }

    // 6. coInvoke with prvalue argument & lvalue/rvalue lambda captures
    {
      auto coro = []() -> CoroutineTask<> {
        // 6a. Prvalue argument: 0 copies, 1 move (directly into callable value-param)
        const int c0 = RetProbe::copies.load();
        const int m0 = RetProbe::moves.load();
        int v = co_await coInvoke([](RetProbe p) { return p.val; }, RetProbe {110});
        EXPECT(v == 110);
        EXPECT_MSG(RetProbe::copies.load() - c0 == 0, "coInvoke(prvalue arg) copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 0)");
        EXPECT_MSG(RetProbe::moves.load() - m0 == 1, "coInvoke(prvalue arg) moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 1)");

        // 6b. Lvalue lambda capture: 0 copies, 0 moves (CoroutineInvokeAwait stores F = Lambda& reference across co_await)
        RetProbe cap {120};
        auto lvalFn = [cap]() { return cap.val; };
        const int c1 = RetProbe::copies.load();
        const int m1 = RetProbe::moves.load();
        int v1 = co_await coInvoke(lvalFn);
        EXPECT(v1 == 120);
        EXPECT_MSG(RetProbe::copies.load() - c1 == 0, "coInvoke(lval lambda) copies=" + std::to_string(RetProbe::copies.load() - c1) + " (expected 0)");
        EXPECT_MSG(RetProbe::moves.load() - m1 == 0, "coInvoke(lval lambda) moves=" + std::to_string(RetProbe::moves.load() - m1) + " (expected 0)");

        // 6c. Rvalue lambda capture: 0 copies, 1 move
        const int c2 = RetProbe::copies.load();
        const int m2 = RetProbe::moves.load();
        int v2 = co_await coInvoke([cap = RetProbe {130}]() { return cap.val; });
        EXPECT(v2 == 130);
        EXPECT_MSG(RetProbe::copies.load() - c2 == 0, "coInvoke(rval lambda) copies=" + std::to_string(RetProbe::copies.load() - c2) + " (expected 0)");
        EXPECT_MSG(RetProbe::moves.load() - m2 == 1, "coInvoke(rval lambda) moves=" + std::to_string(RetProbe::moves.load() - m2) + " (expected 1)");
      };
      coro().wait();
    }

    // 7. CoroutineTask<>::deferred with lvalue & rvalue lambda captures (no args)
    {
      RetProbe cap {140};
      auto lvalCoro = [cap]() -> CoroutineTask<int> { co_return cap.val; };

      const int c0 = RetProbe::copies.load();
      const int m0 = RetProbe::moves.load();
      auto d1 = CoroutineTask<>::deferred(lvalCoro);
      EXPECT_MSG(RetProbe::copies.load() - c0 == 1, "deferred(lval lambda) copies=" + std::to_string(RetProbe::copies.load() - c0) + " (expected 1)");
      EXPECT_MSG(RetProbe::moves.load() - m0 == 0, "deferred(lval lambda) moves=" + std::to_string(RetProbe::moves.load() - m0) + " (expected 0)");
      EXPECT(d1.wait() == 140);

      const int c1 = RetProbe::copies.load();
      const int m1 = RetProbe::moves.load();
      auto d2 = CoroutineTask<>::deferred([cap = RetProbe {150}]() -> CoroutineTask<int> { co_return cap.val; });
      EXPECT_MSG(RetProbe::copies.load() - c1 == 0, "deferred(rval lambda) copies=" + std::to_string(RetProbe::copies.load() - c1) + " (expected 0)");
      EXPECT_MSG(RetProbe::moves.load() - m1 == 1, "deferred(rval lambda) moves=" + std::to_string(RetProbe::moves.load() - m1) + " (expected 1)");
      EXPECT(d2.wait() == 150);
    }
  }, true);

  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();

  EXPECT_MSG(RetProbe::live.load() == 0, "RetProbe leak: live=" + std::to_string(RetProbe::live.load()));
}

// ============================================================================
// 12. CoroutineTask<std::unique_ptr<T>> & coInvoke with move-only payloads
// ============================================================================
void test_coroutine_move_only_unique_ptr() {
  lsNotice() << "=== CoroutineTask & coInvoke with std::unique_ptr (move-only) ===";

  std::atomic<int> liveResources {0};

  struct UniqueResource {
    std::atomic<int> *live;
    int id = 0;
    std::string tag;

    UniqueResource(std::atomic<int> *l, int i, std::string t) : live(l), id(i), tag(std::move(t)) { ++(*live); }
    UniqueResource(const UniqueResource &) = delete;
    UniqueResource &operator=(const UniqueResource &) = delete;
    UniqueResource(UniqueResource &&) = delete;
    UniqueResource &operator=(UniqueResource &&) = delete;
    ~UniqueResource() { --(*live); }
  };

  using ResourcePtr = std::unique_ptr<UniqueResource>;

  Instance<ThreadPool>::create("Main3UniquePtrPool");

  Thread driver("co-unique-driver");
  driver.start();

  Thread worker("co-unique-worker");
  worker.start();

  int directId = 0;
  std::string directTag;
  int nestedId = 0;
  std::string nestedTag;
  int invokeTransformedId = 0;
  std::string invokeTransformedTag;
  bool customAwaitOk = false;

  driver.invoke([&]() {
    // 1. Direct CoroutineTask<std::unique_ptr<T>> with wait()
    auto makeResource = [&liveResources](int id, std::string tag) -> CoroutineTask<ResourcePtr> {
      co_await coTimeout(5);
      co_return std::make_unique<UniqueResource>(&liveResources, id, std::move(tag));
    };

    {
      ResourcePtr p = makeResource(101, "direct-wait").wait();
      EXPECT_MSG(p != nullptr, "direct wait() returned null unique_ptr");
      if (p) {
        directId = p->id;
        directTag = p->tag;
      }
    }

    // 2. Nested co_await CoroutineTask<std::unique_ptr<T>> + coInvoke returning & accepting unique_ptr
    auto pipeline = [&]() -> CoroutineTask<ResourcePtr> {
      // Nested co_await of CoroutineTask<ResourcePtr>
      ResourcePtr first = co_await makeResource(202, "nested-step");
      EXPECT_MSG(first != nullptr, "nested co_await returned null unique_ptr");

      // coInvoke returning std::unique_ptr on ThreadPool
      ResourcePtr fromPool = co_await coInvoke([&liveResources]() -> ResourcePtr {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return std::make_unique<UniqueResource>(&liveResources, 303, "pool-created");
      });
      EXPECT_MSG(fromPool != nullptr, "coInvoke on ThreadPool returned null unique_ptr");

      // coInvoke on explicit Thread accepting std::unique_ptr by move and returning modified std::unique_ptr
      ResourcePtr transformed = co_await coInvoke(&worker, [](ResourcePtr in, int delta) -> ResourcePtr {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (in) {
          in->id += delta;
          in->tag += "+worker";
        }
        return in;
      }, std::move(fromPool), 100);

      if (transformed) {
        invokeTransformedId = transformed->id;
        invokeTransformedTag = transformed->tag;
      }

      if (first && transformed) {
        first->id += transformed->id;
        first->tag += "|" + transformed->tag;
      }
      co_return first;
    };

    {
      ResourcePtr finalPtr = pipeline().wait();
      EXPECT_MSG(finalPtr != nullptr, "pipeline wait() returned null unique_ptr");
      if (finalPtr) {
        nestedId = finalPtr->id;
        nestedTag = finalPtr->tag;
      }
    }

    // 3. Direct CoroutineAwait<std::unique_ptr<T>> with setData / emplaceData
    {
      auto customAwaitTask = [&liveResources]() -> CoroutineTask<bool> {
        ResourcePtr p = co_await CoroutineAwait<ResourcePtr>([&liveResources](CoroutineHandle h) {
          h.promise().setData(std::make_unique<UniqueResource>(&liveResources, 555, "custom-await"));
          h.resume();
        });
        co_return p && p->id == 555 && p->tag == "custom-await";
      };
      customAwaitOk = customAwaitTask().wait();
    }
  }, true);

  worker.quit();
  worker.waitFinished();
  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();

  EXPECT_MSG(directId == 101 && directTag == "direct-wait", "unexpected direct result: id=" + std::to_string(directId) + " tag='" + directTag + "'");
  EXPECT_MSG(invokeTransformedId == 403 && invokeTransformedTag == "pool-created+worker", "unexpected coInvoke transform result: id=" + std::to_string(invokeTransformedId) + " tag='" + invokeTransformedTag + "'");
  EXPECT_MSG(nestedId == 605 && nestedTag == "nested-step|pool-created+worker", "unexpected nested pipeline result: id=" + std::to_string(nestedId) + " tag='" + nestedTag + "'");
  EXPECT_MSG(customAwaitOk, "CoroutineAwait<std::unique_ptr> failed");
  EXPECT_MSG(liveResources.load() == 0, "UniqueResource leak: live=" + std::to_string(liveResources.load()));
}

// ============================================================================
// 13. Task & AbstractTask with AnyData (inline, cross-thread & reuse)
// ============================================================================
void test_task() {
  lsNotice() << "=== Task & AbstractTask with AnyData ===";

  std::atomic<int> liveResources {0};

  struct Payload {
    std::atomic<int> *live;
    int value = 0;
    std::string name;

    Payload(std::atomic<int> *l, int v, std::string n) : live(l), value(v), name(std::move(n)) { ++(*live); }
    Payload(const Payload &o) : live(o.live), value(o.value), name(o.name) { ++(*live); }
    Payload(Payload &&o) noexcept : live(o.live), value(o.value), name(std::move(o.name)) { ++(*live); }
    Payload &operator=(const Payload &) = default;
    Payload &operator=(Payload &&) = default;
    ~Payload() { --(*live); }
  };

  Thread worker("task-worker");
  worker.start();

  // 1. Inline execution (thread == nullptr) & reusable runs
  {
    int observedVal = 0;
    std::string observedName;
    int runCount = 0;

    auto task = std::shared_ptr<AbstractTask>(new Task([&](std::any *data) {
      const auto &p = std::any_cast<const Payload &>(*data);
      observedVal = p.value;
      observedName = p.name;
      ++runCount;
    }));

    EXPECT_MSG(task->empty(), "newly created Task must have empty AnyData");
    task->setData(Payload {&liveResources, 77, "inline-payload"});
    EXPECT_MSG(!task->empty(), "Task must not be empty after setData");
    EXPECT_MSG(task->data<Payload>().value == 77, "Task::data<Payload>() mismatch");

    (*task)();
    (*task)();  // second run: copyable AnyData must remain intact

    EXPECT_MSG(!task->running(), "inline Task must not stay in running state after completion");
    EXPECT_MSG(runCount == 2, "expected 2 runs of reusable Task, got " + std::to_string(runCount));
    EXPECT_MSG(observedVal == 77 && observedName == "inline-payload", "unexpected inline payload: val=" + std::to_string(observedVal) + " name='" + observedName + "'");
  }
  EXPECT_MSG(liveResources.load() == 0, "Payload leaked after inline Task: live=" + std::to_string(liveResources.load()));

  // 2. Cross-thread execution on worker Thread
  {
    AbstractThread *caller = AbstractThread::current();
    AbstractThread::Waiter waiter;
    std::atomic<int> workerVal {0};
    std::string workerName;
    std::atomic<bool> ranOnWorker {false};

    auto task = std::shared_ptr<AbstractTask>(new Task([&](std::any *data) {
      ranOnWorker.store(AbstractThread::current() == &worker, std::memory_order_relaxed);
      const auto &p = std::any_cast<const Payload &>(*data);
      workerVal.store(p.value, std::memory_order_relaxed);
      workerName = p.name;
      caller->invoke([&waiter]() { waiter.complete(); });
    }, &worker));

    task->setData(Payload {&liveResources, 99, "worker-payload"});
    (*task)();
    waiter.wait();

    // Barrier: wait until task->running_ flips to false after callback returns
    worker.invoke([]() {}, true);

    EXPECT_MSG(ranOnWorker.load(), "Task did not execute on target worker thread");
    EXPECT_MSG(!task->running(), "worker Task still marked running after completion");
    EXPECT_MSG(workerVal.load() == 99 && workerName == "worker-payload", "unexpected worker payload: val=" + std::to_string(workerVal.load()) + " name='" + workerName + "'");
  }
  EXPECT_MSG(liveResources.load() == 0, "Payload leaked after worker Task: live=" + std::to_string(liveResources.load()));

  worker.quit();
  worker.waitFinished();
}

// ============================================================================
// 14. WebSocket binary frames (7/16/64-bit length), Ping/Pong & mask check
// ============================================================================
void test_websocket_frames_and_ping_pong() {
  lsNotice() << "=== WebSocket binary frames (125 / 16-bit / 64-bit), Ping/Pong & mask check ===";

  HttpServer server;
  std::atomic<int> serverMsgs {0};
  std::atomic<bool> serverRejectedUnmasked {false};

  server.addRoute("/ws", HttpServer::Request::Method::Get, [](const HttpServer::Request &req) {
    if (!req.switchingProtocols()) {
      req.response()->setStatusCode(HttpServer::Response::StatusCode::BadRequest);
      req.response()->send();
    }
  });

  server.webSocketReceived.connect([&server, &serverMsgs](const HttpSocket *socket, const DataArray &msg, bool bin) {
    ++serverMsgs;
    // Echo binary/text frames back to the sender
    server.webSocketSend(socket, msg, bin);
  });

  const bool listenOk = server.listen(0);
  EXPECT_MSG(listenOk, "HttpServer::listen(0) failed");
  if (!listenOk) return;

  const uint16_t port = server.port();
  EXPECT(port > 0);

  // Build deterministic binary payloads covering all 3 RFC 6455 length encodings:
  //   - 100 bytes   -> 7-bit length (<= 125)
  //   - 1000 bytes  -> 16-bit extended length (126)
  //   - 70000 bytes -> 64-bit extended length (127)
  auto makeBinaryPayload = [](std::size_t size, uint8_t seed) {
    DataArray da(size);
    for (std::size_t i = 0; i < size; ++i) da[i] = static_cast<uint8_t>((i * 31 + seed) & 0xFF);
    return da;
  };

  const DataArray payloadSmall = makeBinaryPayload(100, 1);
  const DataArray payloadMedium = makeBinaryPayload(1000, 2);
  const DataArray payloadLarge = makeBinaryPayload(70000, 3);

  // --------------------------------------------------------------------------
  // Part A: Binary 7-bit, 16-bit, 64-bit frames + client Ping -> server Pong
  // --------------------------------------------------------------------------
  {
    HttpSocket *client = HttpSocket::create();
    AbstractThread::Waiter waiter;
    bool timedOut = false;

    int step = 0;
    bool smallOk = false;
    bool mediumOk = false;
    bool largeOk = false;
    bool afterPingOk = false;
    bool allBinaryFlags = true;

    FunctionConnectionGuardList guards;

    guards += client->stateChanged.connect<AbstractFunctionConnector::Connection::Direct>([&](AbstractSocket::State state) {
      if (state == AbstractSocket::State::Active) {
        EXPECT_MSG(client->webSocketUpgrade("/ws", "localhost"), "webSocketUpgrade failed");
      } else if (state == AbstractSocket::State::Unconnected) {
        if (waiter.waiting()) waiter.complete();
      }
    });

    guards += client->webSocketConnected.connect<AbstractFunctionConnector::Connection::Direct>([&]() {
      step = 1;
      EXPECT_MSG(client->webSocketSend(payloadSmall, true), "send small binary frame failed");
    });

    guards += client->webSocketReceived.connect<AbstractFunctionConnector::Connection::Direct>([&](const DataArray &msg, bool bin) {
      if (!bin) allBinaryFlags = false;
      if (step == 1) {
        smallOk = (msg == payloadSmall);
        step = 2;
        EXPECT_MSG(client->webSocketSend(payloadMedium, true), "send medium (16-bit) binary frame failed");
      } else if (step == 2) {
        mediumOk = (msg == payloadMedium);
        step = 3;
        EXPECT_MSG(client->webSocketSend(payloadLarge, true), "send large (64-bit) binary frame failed");
      } else if (step == 3) {
        largeOk = (msg == payloadLarge);
        step = 4;

        // Send a raw masked Ping frame (opcode 0x9, FIN=1, MASK=1, payload="hb-42")
        // Server must reply with an unmasked Pong frame (0xA) without emitting webSocketReceived.
        const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
        const char pingText[] = "hb-42";
        DataArray pingFrame(2 + 4 + 5);
        pingFrame[0] = 0x89;  // FIN | Ping
        pingFrame[1] = 0x80 | 5;
        std::memcpy(pingFrame.data() + 2, mask, 4);
        for (int i = 0; i < 5; ++i) pingFrame[6 + i] = static_cast<uint8_t>(pingText[i]) ^ mask[i & 3];
        client->write(pingFrame);

        // Immediately follow with another binary frame to verify Pong is cleanly consumed
        EXPECT_MSG(client->webSocketSend(payloadSmall, true), "send post-ping binary frame failed");
      } else if (step == 4) {
        afterPingOk = (msg == payloadSmall);
        client->disconnect();
      }
    });

    const int timeoutId = AbstractThread::current()->appendTimerTask(4000, [&]() {
      timedOut = true;
      client->close();
      if (waiter.waiting()) waiter.complete();
    });

    EXPECT(client->connect("127.0.0.1", port));
    waiter.wait();
    AbstractThread::current()->removeTimer(timeoutId);

    guards.clear();
    client->destroy();

    EXPECT_MSG(!timedOut, "WebSocket binary/ping-pong roundtrip timed out at step " + std::to_string(step));
    EXPECT_MSG(allBinaryFlags, "expected bin == true for all binary frames");
    EXPECT_MSG(smallOk, "small binary frame (<= 125 bytes) mismatch");
    EXPECT_MSG(mediumOk, "medium binary frame (16-bit length, 1000 bytes) mismatch");
    EXPECT_MSG(largeOk, "large binary frame (64-bit length, 70000 bytes) mismatch");
    EXPECT_MSG(afterPingOk, "frame after Ping/Pong exchange failed or Pong leaked into webSocketReceived");
    EXPECT_MSG(serverMsgs.load() == 4, "expected 4 data frames on server (Ping must not trigger webSocketReceived), got " + std::to_string(serverMsgs.load()));
  }

  // --------------------------------------------------------------------------
  // Part B: Server must reject unmasked client frames per RFC 6455
  // --------------------------------------------------------------------------
  {
    HttpSocket *badClient = HttpSocket::create();
    AbstractThread::Waiter waiter;
    bool timedOut = false;
    bool upgraded = false;

    FunctionConnectionGuardList guards;

    guards += badClient->stateChanged.connect<AbstractFunctionConnector::Connection::Direct>([&](AbstractSocket::State state) {
      if (state == AbstractSocket::State::Active) {
        badClient->webSocketUpgrade("/ws", "localhost");
      } else if (state == AbstractSocket::State::Unconnected) {
        if (upgraded) serverRejectedUnmasked.store(true);
        if (waiter.waiting()) waiter.complete();
      }
    });

    guards += badClient->webSocketConnected.connect<AbstractFunctionConnector::Connection::Direct>([&]() {
      upgraded = true;
      // Construct an UNMASKED client frame (mask = false) — violates RFC 6455 Section 5.1
      DataArray unmaskedFrame;
      HttpSocket::makeWebSocketFrame(DataArray("unmasked"), &unmaskedFrame, false, false);
      badClient->write(unmaskedFrame);
    });

    const int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&]() {
      timedOut = true;
      badClient->close();
      if (waiter.waiting()) waiter.complete();
    });

    EXPECT(badClient->connect("127.0.0.1", port));
    waiter.wait();
    AbstractThread::current()->removeTimer(timeoutId);

    guards.clear();
    badClient->destroy();

    EXPECT_MSG(!timedOut, "server did not close connection on unmasked client WebSocket frame");
    EXPECT_MSG(serverRejectedUnmasked.load(), "server failed to disconnect client sending unmasked frame");
    EXPECT_MSG(serverMsgs.load() == 4, "unmasked frame must not be delivered to webSocketReceived");
  }

  server.close();
}

// ============================================================================
// 15. Cache<T> — TTL, Stale-While-Revalidate, refresh() & concurrent readers
// ============================================================================
void test_cache() {
  lsNotice() << "=== Cache<T> (TTL, Stale-While-Revalidate & refresh) ===";

  struct Entry {
    int version = 0;
    std::string label;
  };

  Thread updaterThread("cache-updater");
  updaterThread.start();

  // 1. Starts expired -> first acquire() triggers update() once; store() resets TTL
  {
    Cache<Entry> cache(500);
    EXPECT_MSG(cache.expired(), "new Cache must start in expired state");

    std::atomic<int> updateCalls {0};
    FunctionConnectionGuard g = cache.update.connect<AbstractFunctionConnector::Connection::Direct>([&]() { ++updateCalls; });

    {
      auto lock = cache.acquire();
      lock->version = 1;
      lock->label = "initial";
      cache.touch();
    }

    EXPECT_MSG(updateCalls.load() == 1, "first acquire() must emit update() once");
    EXPECT_MSG(!cache.expired(), "Cache must not be expired right after touch()");

    // Fresh Shared reads must not re-trigger update()
    {
      auto r1 = cache.acquire<Mode::Lock::Shared>();
      auto r2 = cache.acquire<Mode::Lock::Shared>();
      EXPECT(r1->version == 1 && r1->label == "initial");
      EXPECT(r2->version == 1 && r2->label == "initial");
    }
    EXPECT_MSG(updateCalls.load() == 1, "fresh reads must not emit update()");

    // Force invalidation via refresh()
    cache.refresh();
    EXPECT_MSG(cache.expired(), "Cache must be expired after refresh()");
    EXPECT_MSG(updateCalls.load() == 2, "refresh() must emit update() once");
    // Second refresh() while update is already in flight (expire_ == 0) is a no-op
    cache.refresh();
    EXPECT_MSG(updateCalls.load() == 2, "duplicate refresh() while updating must be ignored");

    cache.store({2, "stored"});
    EXPECT_MSG(!cache.expired(), "Cache must be fresh after store()");
    {
      auto r = cache.acquire<Mode::Lock::Shared>();
      EXPECT(r->version == 2 && r->label == "stored");
    }
  }

  // 2. Stale-While-Revalidate across threads:
  //    When TTL expires, only one caller triggers async refresh on updaterThread;
  //    concurrent readers immediately receive the stale value without blocking.
  {
    Cache<Entry> cache(30);
    cache.store({10, "v10"});

    std::atomic<int> updateEmits {0};
    std::atomic<bool> refreshStarted {false};
    std::atomic<bool> allowFinish {false};

    FunctionConnectionGuard g;
    updaterThread.invoke([&]() {
      g = cache.update.connect([&]() {
        updateEmits.fetch_add(1, std::memory_order_relaxed);
        refreshStarted.store(true, std::memory_order_release);
        while (!allowFinish.load(std::memory_order_acquire)) { std::this_thread::yield(); }
        auto lock = cache.acquire();
        lock->version = 20;
        lock->label = "v20";
        cache.touch();
      });
    }, true);

    // Wait for TTL (30ms) to expire
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT(cache.expired());

    // Launch multiple concurrent readers right after expiration
    constexpr int kReaders = 4;
    std::vector<std::thread> readers;
    std::atomic<int> sawStale {0};
    for (int i = 0; i < kReaders; ++i) {
      readers.emplace_back([&]() {
        auto r = cache.acquire<Mode::Lock::Shared>();
        if (r->version == 10 && r->label == "v10") sawStale.fetch_add(1, std::memory_order_relaxed);
      });
    }
    for (auto &t : readers) t.join();

    EXPECT_MSG(sawStale.load() == kReaders, "all concurrent readers during refresh must receive stale value v10, got " + std::to_string(sawStale.load()));

    // Wait until updaterThread enters callback, then let it finish
    while (!refreshStarted.load(std::memory_order_acquire)) { std::this_thread::yield(); }
    allowFinish.store(true, std::memory_order_release);
    updaterThread.invoke([]() {}, true);

    EXPECT_MSG(updateEmits.load() == 1, "expected single update() emit across concurrent readers, got " + std::to_string(updateEmits.load()));
    EXPECT_MSG(!cache.expired(), "Cache must be fresh after async update");

    auto fresh = cache.acquire<Mode::Lock::Shared>();
    EXPECT_MSG(fresh->version == 20 && fresh->label == "v20", "expected updated value v20");

    updaterThread.invoke([&]() { g = {}; }, true);
  }

  updaterThread.quit();
  updaterThread.waitFinished();
}

// ============================================================================
// 16. HttpSocket chunked: split 0\r\n + \r\n & sequential keep-alive
// ============================================================================
void test_http_chunked_split_and_keepalive() {
  lsNotice() << "=== HttpSocket chunked split terminator & keep-alive ===";

  ListenSocket listener;
  struct ServerPeer : public AbstractSocket {
    int step = 0;
    DataArray rx;

    void readEvent() override {
      rx += read();
      if (step == 0 && rx.view().find("\r\n\r\n") != std::string_view::npos) {
        rx.clear();
        step = 1;
        // 1. Send headers + chunk + "0\r\n" without the trailing "\r\n"
        write(
            "HTTP/1.1 200 OK\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
            "5\r\nhello\r\n"
            "0\r\n");
        // Flush the final "\r\n" in a separate TCP segment
        Timer::single(15, [this]() {
          if (state_ == Active) write("\r\n");
        });
      } else if (step == 1 && rx.view().find("\r\n\r\n") != std::string_view::npos) {
        rx.clear();
        step = 2;
        // 2. Chunked response with trailer headers
        write(
            "HTTP/1.1 200 OK\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
            "6\r\nworld!\r\n"
            "0\r\nX-Checksum: 1234\r\n\r\n");
      } else if (step == 2 && rx.view().find("\r\n\r\n") != std::string_view::npos) {
        rx.clear();
        step = 3;
        // 3. Regular Content-Length response on the same keep-alive connection
        write(
            "HTTP/1.1 200 OK\r\n"
            "Content-Length: 2\r\n\r\n"
            "ok");
      }
    }
  };

  std::unique_ptr<ServerPeer> serverPeer;
  AbstractThread::Waiter waiter;
  bool timedOut = false;
  int phase = 0;

  DataArray body1;
  DataArray body2;
  DataArray body3;
  bool allParsedOk = true;

  FunctionConnectionGuardList guards;
  guards += listener.incoming.connect([&](int fd, const std::string &, bool *accept) {
    serverPeer = std::make_unique<ServerPeer>();
    serverPeer->setDescriptor(fd);
    *accept = true;
  });

  EXPECT_MSG(listener.listen("127.0.0.1", 0), "ListenSocket::listen failed");
  const uint16_t port = listener.port();
  EXPECT(port > 0);

  HttpSocket *client = HttpSocket::create();
  guards += client->stateChanged.connect<AbstractFunctionConnector::Connection::Direct>([&](AbstractSocket::State state) {
    if (state == AbstractSocket::State::Active && phase == 0) {
      phase = 1;
      HttpSocket::Request req(HttpSocket::Request::Method::Get, "/chunk-split");
      req.addHeaderItem("Host: 127.0.0.1");
      req.send(client);
    } else if (state == AbstractSocket::State::Unconnected) {
      if (waiter.waiting()) waiter.complete();
    }
  });

  guards += client->received.connect<AbstractFunctionConnector::Connection::Direct>([&](const DataArray &raw) {
    HttpSocket::Response resp(raw);
    if (resp.fail() || resp.statusCode() != HttpSocket::Response::StatusCode::Ok) allParsedOk = false;
    if (phase == 1) {
      body1 = resp.content();
      phase = 2;
      HttpSocket::Request req(HttpSocket::Request::Method::Get, "/chunk-trailer");
      req.addHeaderItem("Host: 127.0.0.1");
      req.send(client);
    } else if (phase == 2) {
      body2 = resp.content();
      phase = 3;
      HttpSocket::Request req(HttpSocket::Request::Method::Get, "/after-chunked");
      req.addHeaderItem("Host: 127.0.0.1");
      req.send(client);
    } else if (phase == 3) {
      body3 = resp.content();
      client->disconnect();
    }
  });

  const int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&]() {
    timedOut = true;
    client->close();
    if (waiter.waiting()) waiter.complete();
  });

  EXPECT(client->connect("127.0.0.1", port));
  waiter.wait();
  AbstractThread::current()->removeTimer(timeoutId);

  guards.clear();
  if (serverPeer) serverPeer->close();
  client->destroy();
  listener.close();

  EXPECT_MSG(!timedOut, "chunked split/keep-alive test timed out at phase " + std::to_string(phase));
  EXPECT_MSG(allParsedOk, "one or more keep-alive responses failed to parse");
  EXPECT_MSG(body1 == DataArray("hello"), "unexpected body1");
  EXPECT_MSG(body2 == DataArray("world!"), "unexpected body2");
  EXPECT_MSG(body3 == DataArray("ok"), "unexpected body3");
}

// ============================================================================
// 17. HttpServer / HttpSocket pipelining rejection (DoS protection)
// ============================================================================
void test_http_pipelining_rejected() {
  lsNotice() << "=== HttpServer / HttpSocket pipelining rejection ===";

  HttpServer server;
  std::atomic<int> getHandled {0};
  std::atomic<int> chunkedHandled {0};

  server.addRoute("/ping", HttpServer::Request::Method::Get, [&](const HttpServer::Request &req) {
    getHandled.fetch_add(1, std::memory_order_relaxed);
    HttpServer::Response *resp = req.response();
    resp->setStatusCode(HttpServer::Response::StatusCode::Ok);
    resp->setContent(DataArray("1"));
    resp->send();
  });

  server.addRoute("/ping-chunked", HttpServer::Request::Method::Post, [&](const HttpServer::Request &req) {
    chunkedHandled.fetch_add(1, std::memory_order_relaxed);
    HttpServer::Response *resp = req.response();
    resp->setStatusCode(HttpServer::Response::StatusCode::Ok);
    resp->setContent(DataArray("1"));
    resp->send();
  });

  const bool listenOk = server.listen(0);
  EXPECT_MSG(listenOk, "HttpServer::listen(0) failed");
  if (!listenOk) return;

  const uint16_t port = server.port();
  EXPECT(port > 0);

  // 1. Burst of 100000 pipelined GET requests must be rejected without stack overflow
  {
    constexpr int kRequests = 100000;
    HttpSocket *client = HttpSocket::create();
    AbstractThread::Waiter waiter;
    bool timedOut = false;

    FunctionConnectionGuardList guards;

    guards += client->stateChanged.connect<AbstractFunctionConnector::Connection::Direct>([&](AbstractSocket::State state) {
      if (state == AbstractSocket::State::Active) {
        const std::string singleReq = "GET /ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        DataArray burst;
        burst.reserve(singleReq.size() * kRequests);
        for (int i = 0; i < kRequests; ++i) burst += singleReq;
        client->write(burst);
      } else if (state == AbstractSocket::State::Unconnected) {
        if (waiter.waiting()) waiter.complete();
      }
    });

    const int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&]() {
      timedOut = true;
      client->close();
      if (waiter.waiting()) waiter.complete();
    });

    EXPECT(client->connect("127.0.0.1", port));
    waiter.wait();
    AbstractThread::current()->removeTimer(timeoutId);

    guards.clear();
    client->destroy();

    EXPECT_MSG(!timedOut, "pipelining flood was not disconnected promptly");
    EXPECT_MSG(getHandled.load() <= 1, "server must reject pipelined GET burst, handled=" + std::to_string(getHandled.load()));
  }

  // 2. Pipelined request trailing a chunked body in the same segment must be rejected
  {
    HttpSocket *client = HttpSocket::create();
    AbstractThread::Waiter waiter;
    bool timedOut = false;
    int clientResponses = 0;

    FunctionConnectionGuardList guards;

    guards += client->stateChanged.connect<AbstractFunctionConnector::Connection::Direct>([&](AbstractSocket::State state) {
      if (state == AbstractSocket::State::Active) {
        client->write(
            "POST /ping-chunked HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
            "5\r\nhello\r\n"
            "0\r\n\r\n"
            "GET /ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
      } else if (state == AbstractSocket::State::Unconnected) {
        if (waiter.waiting()) waiter.complete();
      }
    });

    guards += client->received.connect<AbstractFunctionConnector::Connection::Direct>([&](const DataArray &) { ++clientResponses; });

    const int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&]() {
      timedOut = true;
      client->close();
      if (waiter.waiting()) waiter.complete();
    });

    EXPECT(client->connect("127.0.0.1", port));
    waiter.wait();
    AbstractThread::current()->removeTimer(timeoutId);

    guards.clear();
    client->destroy();

    EXPECT_MSG(!timedOut, "chunked pipelining was not disconnected promptly");
    EXPECT_MSG(chunkedHandled.load() == 0, "server must not execute pipelined chunked request");
    EXPECT_MSG(clientResponses == 0, "client must not receive response for rejected chunked pipelining");
  }

  server.close();
}

// ============================================================================
// 18. CoroutineTask move semantics & CoroutineTask<T>::Deferred
// ============================================================================
void test_coroutine_move_and_deferred() {
  lsNotice() << "=== CoroutineTask move semantics & CoroutineTask<T>::Deferred ===";

  Instance<ThreadPool>::create("Main3DeferredPool", 3);

  Thread driver("co-deferred-driver");
  driver.start();

  int eagerVectorSum = 0;
  int deferredParallelSum = 0;
  int deferredAutoStartSum = 0;
  int memberDeferredSum = 0;
  bool voidDeferredRan = false;
  bool unusedDestroyedWithoutRunning = true;
  bool caughtDeferredException = false;
  std::string caughtDeferredMsg;
  std::string uniqueAnyResult;
  int uniquePtrValue = 0;

  driver.invoke([&]() {
    // 1. Move semantics of CoroutineTask<T>: storage in std::vector and reallocation on growth
    {
      auto makeStep = [](int id, int delayMs) -> CoroutineTask<int> {
        int v = co_await coInvoke([id, delayMs]() {
          std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
          return id * 10;
        });
        co_return v;
      };

      std::vector<CoroutineTask<int>> running;
      // Intentionally omit reserve() to force vector reallocation while coroutines are running
      for (int i = 1; i <= 4; ++i) { running.push_back(makeStep(i, 10)); }

      auto collect = [&]() -> CoroutineTask<int> {
        int total = 0;
        for (auto &t : running) total += co_await t;
        co_return total;
      };
      eagerVectorSum = collect().wait();
    }

    // 2. CoroutineTask<>::deferred: lazy start, parallel launch via start(),
    //    auto-start via co_await, and safe prvalue argument forwarding
    {
      std::atomic<int> startedCount {0};

      auto step = [&startedCount](int id, std::string tag) -> CoroutineTask<int> {
        startedCount.fetch_add(1, std::memory_order_relaxed);
        co_await coTimeout(5);
        co_return id + static_cast<int>(tag.size());
      };

      std::vector<CoroutineTask<int>::Deferred> batch;
      batch.push_back(CoroutineTask<>::deferred(step, 10, std::string("alpha")));
      batch.push_back(CoroutineTask<>::deferred(step, 20, std::string("beta")));
      batch.push_back(CoroutineTask<>::deferred(step, 30, std::string("gamma")));

      EXPECT_MSG(startedCount.load() == 0, "deferred tasks must not start before start()/co_await/wait()");
      for (const auto &t : batch) EXPECT(!t.started());

      // Start all deferred tasks in the container in parallel
      for (auto &t : batch) t.start();
      for (const auto &t : batch) EXPECT(t.started());
      EXPECT_MSG(startedCount.load() == 3, "all 3 deferred tasks must have started");

      // Repeated start() calls must be idempotent
      batch[0].start();
      EXPECT_MSG(startedCount.load() == 3, "second start() must be a no-op");

      auto awaitAll = [&]() -> CoroutineTask<int> {
        int sum = 0;
        for (auto &t : batch) sum += co_await t;
        co_return sum;
      };
      deferredParallelSum = awaitAll().wait();

      // Auto-start on direct co_await without an explicit start() call
      auto d1 = CoroutineTask<>::deferred(step, 100, std::string("x"));
      auto d2 = CoroutineTask<>::deferred(step, 200, std::string("yz"));
      auto awaitAuto = [&]() -> CoroutineTask<int> {
        int a = co_await d1;
        int b = co_await d2;
        co_return a + b;
      };
      deferredAutoStartSum = awaitAuto().wait();
      EXPECT(d1.started() && d2.started());
    }

    // 3. Destruction of an unstarted Deferred task without side effects or leaks
    {
      std::vector<CoroutineTask<int>::Deferred> abandoned;
      for (int i = 0; i < 3; ++i) {
        abandoned.push_back(CoroutineTask<>::deferred([&unusedDestroyedWithoutRunning]() -> CoroutineTask<int> {
          unusedDestroyedWithoutRunning = false;
          co_return 1;
        }));
      }
      // abandoned is destroyed here without calling start()
    }

    // 4. Member functions (with and without arguments)
    {
      struct Service {
        int base = 50;
        CoroutineTask<int> noArgs() {
          co_await coTimeout(5);
          co_return base;
        }
        CoroutineTask<int> withArgs(int a, int b) {
          co_await coTimeout(5);
          co_return base + a + b;
        }
      };

      Service svc;
      auto dNoArgs = CoroutineTask<>::deferred(&Service::noArgs, &svc);
      auto dWithArgs = CoroutineTask<>::deferred(&Service::withArgs, &svc, 10, 15);
      memberDeferredSum = dNoArgs.wait() + dWithArgs.wait();
    }

    // 5. Void tasks and exception propagation from a deferred coroutine
    {
      auto voidCoro = [&voidDeferredRan]() -> CoroutineTask<> {
        co_await coTimeout(5);
        voidDeferredRan = true;
      };
      auto dVoid = CoroutineTask<>::deferred(voidCoro);
      dVoid.wait();

      auto throwingCoro = []() -> CoroutineTask<int> {
        co_await coTimeout(5);
        throw std::runtime_error("deferred-boom");
        co_return 0;
      };
      auto dThrow = CoroutineTask<>::deferred(throwingCoro);
      try {
        (void)dThrow.wait();
      } catch (const std::runtime_error &e) {
        caughtDeferredException = true;
        caughtDeferredMsg = e.what();
      }
    }

    // 6. Storing heterogeneous tasks and move-only arguments (std::unique_ptr) in UniqueAny
    {
      auto makeStr = [](std::string s) -> CoroutineTask<std::string> {
        co_await coTimeout(5);
        co_return s + "-ok";
      };
      auto consumePtr = [](std::unique_ptr<int> p) -> CoroutineTask<int> {
        co_await coTimeout(5);
        co_return *p + 7;
      };

      std::vector<UniqueAny> mixed;
      mixed.emplace_back(CoroutineTask<>::deferred(makeStr, std::string("any")));
      mixed.emplace_back(CoroutineTask<>::deferred(consumePtr, std::make_unique<int>(35)));

      uniqueAnyResult = mixed[0].cast<CoroutineTask<std::string>::Deferred>().wait();
      uniquePtrValue = mixed[1].cast<CoroutineTask<int>::Deferred>().wait();
    }
  }, true);

  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();

  EXPECT_MSG(eagerVectorSum == 100, "unexpected eagerVectorSum=" + std::to_string(eagerVectorSum));
  EXPECT_MSG(deferredParallelSum == 74, "unexpected deferredParallelSum=" + std::to_string(deferredParallelSum) + " (expected 74)");
  EXPECT_MSG(deferredAutoStartSum == 303, "unexpected deferredAutoStartSum=" + std::to_string(deferredAutoStartSum) + " (expected 303)");
  EXPECT_MSG(unusedDestroyedWithoutRunning, "abandoned Deferred task must not execute on destruction");
  EXPECT_MSG(memberDeferredSum == 125, "unexpected memberDeferredSum=" + std::to_string(memberDeferredSum) + " (expected 125)");
  EXPECT_MSG(voidDeferredRan, "void Deferred task did not run");
  EXPECT_MSG(caughtDeferredException && caughtDeferredMsg == "deferred-boom", "deferred exception not propagated: '" + caughtDeferredMsg + "'");
  EXPECT_MSG(uniqueAnyResult == "any-ok", "unexpected uniqueAnyResult='" + uniqueAnyResult + "'");
  EXPECT_MSG(uniquePtrValue == 42, "unexpected uniquePtrValue=" + std::to_string(uniquePtrValue));
}

// ============================================================================
// 19. Cross-thread coroutine completion (resume_queued from worker) vs move / dtor
// ============================================================================
void test_coroutine_cross_thread_finish_and_move() {
  lsNotice() << "=== Coroutine cross-thread finish vs move / destroy ===";

  Thread driver("co-xthread-driver");
  driver.start();

  Thread worker("co-xthread-worker");
  worker.start();

  constexpr int kIterations = 200;
  std::atomic<int> completedCount {0};
  std::atomic<int> sum {0};

  driver.invoke([&]() {
    auto finishFromWorker = [&worker, &completedCount](int val) -> CoroutineTask<int> {
      co_await CoroutineAwait<void>([&worker](CoroutineHandle h) {
        // Schedule coroutine continuation on the owner thread from the background worker
        worker.invoke([h]() { h.promise().resume_queued(); });
      });
      completedCount.fetch_add(1, std::memory_order_relaxed);
      co_return val * 2;
    };

    for (int i = 0; i < kIterations; ++i) {
      // 1. Move construction racing with worker completion + wait()
      CoroutineTask<int> t1 = finishFromWorker(i);
      std::this_thread::yield();
      CoroutineTask<int> t2 = std::move(t1);
      sum.fetch_add(t2.wait(), std::memory_order_relaxed);

      // 2. Move assignment racing with worker completion
      CoroutineTask<int> t3 = finishFromWorker(1);
      CoroutineTask<int> t4 = finishFromWorker(2);
      std::this_thread::yield();
      t3 = std::move(t4);
      sum.fetch_add(t3.wait(), std::memory_order_relaxed);

      // 3. Detached destruction of CoroutineTask racing with worker completion
      {
        CoroutineTask<int> detached = finishFromWorker(i);
        std::this_thread::yield();
        (void)detached;
      }

      // 4. Nested co_await on a coroutine completed via worker
      auto outer = [&]() -> CoroutineTask<int> {
        int v = co_await finishFromWorker(3);
        co_return v + 1;
      };
      sum.fetch_add(outer().wait(), std::memory_order_relaxed);
    }
  }, true);

  // Barrier: wait for all background tasks and deferred frame destruction tasks on driver
  worker.invoke([]() {}, true);
  driver.invoke([]() {}, true);

  worker.quit();
  worker.waitFinished();
  driver.quit();
  driver.waitFinished();

  // Expected sum per iteration: (i * 2) + (2 * 2) + (3 * 2 + 1) = 2*i + 11
  const int expectedSum = kIterations * (kIterations - 1) + kIterations * 11;
  // 5 coroutines are launched per iteration (t1, t3, t4, detached, inner)
  const int expectedCompleted = kIterations * 5;

  EXPECT_MSG(completedCount.load() == expectedCompleted, "completedCount=" + std::to_string(completedCount.load()) + " (expected " + std::to_string(expectedCompleted) + ")");
  EXPECT_MSG(sum.load() == expectedSum, "sum=" + std::to_string(sum.load()) + " (expected " + std::to_string(expectedSum) + ")");
}

// ============================================================================
// 20. HttpServer::execRule routing (<arg> mid-path, trailing, fallback) & setPeek
// ============================================================================
void test_http_server_routing_and_peek() {
  lsNotice() << "=== HttpServer::execRule routing & setPeek ===";

  struct ProbeHttpServer : public HttpServer {
    using HttpServer::execRule;
    using HttpServer::HttpServer;
  };

  ProbeHttpServer server;
  std::string matchedRoute;
  std::string matchedPath;

  // 1. Exact route
  server.addRoute("/api/v1/status", HttpServer::Request::Method::Get, [&](const HttpServer::Request &req) {
    matchedRoute = "exact";
    matchedPath = req.path();
  });

  // 2. Trailing <arg>: /api/v1/users/<arg>
  server.addRoute("/api/v1/users/<arg>", HttpServer::Request::Method::Get, [&](const HttpServer::Request &req) {
    matchedRoute = "users-trailing";
    matchedPath = req.path();
  });

  // 3. Mid-path <arg>: /api/v1/users/<arg>/profile
  server.addRoute("/api/v1/users/<arg>/profile", HttpServer::Request::Method::Get, [&](const HttpServer::Request &req) {
    matchedRoute = "users-mid";
    matchedPath = req.path();
  });

  // 4. POST route only (to verify method mismatch returns false when no /<arg> POST fallback exists)
  server.addRoute("/api/v1/submit", HttpServer::Request::Method::Post, [&](const HttpServer::Request &req) {
    matchedRoute = "submit-post";
    matchedPath = req.path();
  });

  // Verify setPeek with lvalue functor (0 moves, 1 copy)
  int peekCalls = 0;
  auto peekFn = [&peekCalls](const HttpServer::Request &req, std::any) -> bool {
    ++peekCalls;
    return req.headerItemValue("X-Block") != "1";
  };
  server.setPeek(peekFn);

  auto dispatch = [&](const std::string &rawReq) -> bool {
    matchedRoute.clear();
    matchedPath.clear();
    HttpServer::Request req(rawReq);
    EXPECT(!req.fail());
    return server.execRule(req);
  };

  // Exact match
  EXPECT(dispatch("GET /api/v1/status HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  EXPECT_MSG(matchedRoute == "exact" && matchedPath == "/api/v1/status", "exact route failed: " + matchedRoute);

  // Trailing <arg> match
  EXPECT(dispatch("GET /api/v1/users/42 HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  EXPECT_MSG(matchedRoute == "users-trailing" && matchedPath == "/api/v1/users/42", "trailing <arg> failed: " + matchedRoute);

  // Mid-path <arg> match
  EXPECT(dispatch("GET /api/v1/users/42/profile HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  EXPECT_MSG(matchedRoute == "users-mid" && matchedPath == "/api/v1/users/42/profile", "mid-path <arg> failed: " + matchedRoute);

  // Unmatched GET path (when httpPath is empty, default "/<arg>" GET rule exists and handles 400 BadRequest,
  // whereas unmatched POST path has no "/<arg>" POST rule and must return false)
  EXPECT(!dispatch("POST /api/v1/unknown/path HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  EXPECT(matchedRoute.empty());

  // Method mismatch on existing path
  EXPECT(!dispatch("DELETE /api/v1/submit HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  EXPECT(matchedRoute.empty());

  // setPeek blocking request
  const int callsBeforeBlock = peekCalls;
  EXPECT(dispatch("GET /api/v1/status HTTP/1.1\r\nHost: localhost\r\nX-Block: 1\r\n\r\n"));
  EXPECT_MSG(peekCalls == callsBeforeBlock + 1, "setPeek was not invoked");
  EXPECT_MSG(matchedRoute.empty(), "route handler must not execute when setPeek returns false");
}

// ============================================================================
// 21. Timer::SingleGuard direct init as coroutine watchdog timeout
// ============================================================================
void test_coroutine_single_guard_watchdog() {
  lsNotice() << "=== Coroutine Timer::SingleGuard watchdog ===";

  struct MockOperation {
    CoroutineHandle handle;
    bool cancelled = false;

    CoroutineAwait<std::string> run(int workMs) {
      return CoroutineAwait<std::string>([this, workMs](CoroutineHandle h) {
        handle = h;
        Timer::single(workMs, [this]() {
          if (cancelled || !handle) return;
          CoroutineHandle h = handle;
          handle = {};
          h.promise().setData(std::string("completed"));
          h.promise().resume_queued();
        });
      });
    }

    void abort() {
      if (cancelled || !handle) return;
      cancelled = true;
      CoroutineHandle h = handle;
      handle = {};
      h.promise().setData(std::string("timed-out"));
      h.promise().resume_queued();
    }
  };

  Thread driver("co-watchdog-driver");
  driver.start();

  std::atomic<int> watchdogFires {0};
  bool fastWatchdogStillActive = false;
  bool slowWatchdogConsumed = false;
  std::string fastResult;
  std::string slowResult;

  driver.invoke([&]() {
    auto executeWithTimeout = [&watchdogFires](int workMs, int timeoutMs, bool *activeBeforeReturn) -> CoroutineTask<std::string> {
      MockOperation op;
      Timer::SingleGuard watchdog = Timer::single(timeoutMs, [&op, &watchdogFires]() {
        watchdogFires.fetch_add(1, std::memory_order_relaxed);
        op.abort();
      });
      std::string res = co_await op.run(workMs);
      *activeBeforeReturn = static_cast<bool>(watchdog);
      co_return res;
    };

    auto runner = [&]() -> CoroutineTask<> {
      fastResult = co_await executeWithTimeout(15, 100, &fastWatchdogStillActive);
      slowResult = co_await executeWithTimeout(200, 20, &slowWatchdogConsumed);
      // Wait past the cancelled 100ms timer from the fast call to ensure it never fires
      co_await coTimeout(110);
    };

    runner().wait();
  }, true);

  driver.quit();
  driver.waitFinished();

  EXPECT_MSG(fastResult == "completed", "expected fast operation to complete, got '" + fastResult + "'");
  EXPECT_MSG(fastWatchdogStillActive, "watchdog must still be active before fast coroutine returns");
  EXPECT_MSG(slowResult == "timed-out", "expected slow operation to time out, got '" + slowResult + "'");
  EXPECT_MSG(!slowWatchdogConsumed, "watchdog must be inactive after firing");
  EXPECT_MSG(watchdogFires.load() == 1, "expected exactly 1 watchdog fire, got " + std::to_string(watchdogFires.load()));
}

}  // namespace

int main(int, char **) {
  LogStream::setCompleted(&log_output);
  Thread tstThread("Main3-test");
  tstThread.invoke([&]() {
    test_http_response_parsing();
    test_http_client_post_roundtrip();
    test_coroutine_coInvoke_prvalue_lifetime();
    test_coroutine_exceptions_and_nested_await();
    test_coroutine_multilevel_chain();
    test_timer_coTimeout_and_destroy();
    test_coroutine_coInvoke_member_and_signatures();
    test_coroutine_custom_offset_promise();
    test_coroutine_return_value_categories();
    test_coroutine_return_copy_move_counts();
    test_deferred_and_threadpool_copy_move_counts();
    test_coroutine_move_only_unique_ptr();
    test_task();
    test_websocket_frames_and_ping_pong();
    test_cache();
    test_http_chunked_split_and_keepalive();
    test_http_pipelining_rejected();
    test_coroutine_move_and_deferred();
    test_coroutine_cross_thread_finish_and_move();
    test_http_server_routing_and_peek();
    test_coroutine_single_guard_watchdog();
    tstThread.quit();
  });
  tstThread.start();
  tstThread.waitFinished();

  test_cryptor();

  if (g_failed.load()) {
    lsError() << LogStream::Color::Red << "tests-main3: " << g_failed.load() << '/' << g_total.load() << " checks failed";
    return 1;
  }
  lsNotice() << "tests-main3: " << g_total.load() << " checks passed";
  return 0;
}
