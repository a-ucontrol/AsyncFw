// Tests-main3: HttpSocket::Request (POST + mimeType + body) & HttpSocket::Response
// (valid fields + malformed responses).

#include <atomic>
#include <string>

#include <AsyncFw/DataArray>
#include <AsyncFw/FunctionConnector>
#include <AsyncFw/HttpServer>
#include <AsyncFw/HttpSocket>
#include <AsyncFw/LogStream>
#include <AsyncFw/Thread>
#include <AsyncFw/Timer>
#include <AsyncFw/Cryptor>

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
// 5. Coroutine exception propagation (coInvoke across threads & CoroutineTask::wait)
// ============================================================================
void test_coroutine_exception_propagation() {
  lsNotice() << "=== Coroutine exception propagation ===";

  Instance<ThreadPool>::create("Main3ExcPool");

  Thread driver("co-exc-driver");
  driver.start();

  Thread worker("co-exc-worker");
  worker.start();

  bool caughtInCoroFromPool = false;
  bool caughtInCoroFromThread = false;
  bool caughtInCoroVoid = false;
  bool caughtFromWait = false;
  bool caughtSyncBeforeSuspend = false;
  std::string msgPool;
  std::string msgThread;
  std::string msgVoid;
  std::string msgWait;
  std::string msgSync;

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

    // 5. Exception from coInvoke propagated out of coroutine through wait()
    {
      auto task = [&]() -> CoroutineTask<> { (void)co_await coInvoke(&worker, []() -> int { throw std::runtime_error("rethrow-via-wait"); }); };
      CoroutineTask ct = task();
      try {
        ct.wait();
      } catch (const std::runtime_error &e) {
        caughtInCoroFromThread = true;
        msgThread = e.what();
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
  EXPECT_MSG(caughtInCoroFromThread && msgThread == "rethrow-via-wait", "failed to propagate worker exception through wait(): '" + msgThread + "'");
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

}  // namespace

int main(int, char **) {
  LogStream::setCompleted(&log_output);
  Thread tstThread("Main3-test");
  tstThread.invoke([&]() {
    test_http_response_parsing();
    test_http_client_post_roundtrip();
    test_coroutine_coInvoke_prvalue_lifetime();
    test_coroutine_exception_propagation();
    test_coroutine_exceptions_and_nested_await();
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
