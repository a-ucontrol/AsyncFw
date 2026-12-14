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
                       {"empty input", ""},
                       {"missing CRLFCRLF terminator", "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n"},
                       {"not HTTP protocol", "FTP/1.1 200 OK\r\n\r\n"},
                       {"missing status code", "HTTP/1.1\r\n\r\n"},
                       {"non-numeric status code", "HTTP/1.1 20A OK\r\n\r\n"},
                       {"status code below 100", "HTTP/1.1 99 Info\r\n\r\n"},
                       {"status code above 599", "HTTP/1.1 600 Invalid\r\n\r\n"},
                       {"header line without colon", "HTTP/1.1 200 OK\r\nBrokenHeaderLine\r\n\r\n"},
                       {"header line with empty name", "HTTP/1.1 200 OK\r\n: value\r\n\r\n"},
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
} // namespace
int main(int, char **) {
  LogStream::setCompleted(&log_output);
  Thread tstThread("Main3-test");
  tstThread.invoke([&]() {
    test_http_response_parsing();
    test_http_client_post_roundtrip();
    tstThread.quit();
  });
  tstThread.start();
  tstThread.waitFinished();
  if (g_failed.load()) {
    lsError() << LogStream::Color::Red << "tests-main3: " << g_failed.load() << '/' << g_total.load() << " checks failed";
    return 1;
  }
  lsNotice() << "tests-main3: " << g_total.load() << " checks passed";
  return 0;
}
