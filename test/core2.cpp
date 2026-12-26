// Core2 test suite: TlsContext & AbstractTlsSocket (RSA, ECDSA, Ed25519, Ed448).
//
// Groups:
//   A. TlsContext PKI — key generation, infoKey(), PEM roundtrip, self-signed
//      certificates, CSR generation & CA signing for RSA, ECDSA (prime256v1,
//      secp384r1) and EdDSA (ED25519, ED448).
//   B. TLS Handshake  — end-to-end AbstractTlsSocket + ListenSocket handshakes
//      and bidirectional encrypted I/O for ECDSA, Ed25519, mixed CA/leaf chains,
//      and negative verification failure cases.

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#ifndef _WIN32
  #include <sys/socket.h>
  #include <unistd.h>
#else
  #include <winsock2.h>
#endif

#include <openssl/ssl.h>

#include <AsyncFw/AbstractTlsSocket>
#include <AsyncFw/DataArray>
#include <AsyncFw/FunctionConnector>
#include <AsyncFw/ListenSocket>
#include <AsyncFw/LogStream>
#include <AsyncFw/Thread>
#include <AsyncFw/Timer>
#include <AsyncFw/TlsContext>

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
// Helper socket for in-thread TLS handshake & echo tests
// ============================================================================

class TlsPeerSocket : public AbstractTlsSocket {
public:
  TlsPeerSocket() = default;
  ~TlsPeerSocket() override = default;

  FunctionConnector<>::Protected<TlsPeerSocket> activated;
  FunctionConnector<const DataArray &>::Protected<TlsPeerSocket> received;
  FunctionConnector<>::Protected<TlsPeerSocket> disconnected;

  bool reachedActive = false;
  bool reachedUnconnected = false;
  Error lastError = None;
  std::string lastErrorString;
  DataArray rxBuffer;

protected:
  void stateEvent() override {
    if (state_ == Active) {
      reachedActive = true;
      activated();
    } else if (state_ == Unconnected) {
      reachedUnconnected = true;
      lastError = error_;
      lastErrorString = errorString_;
      disconnected();
    }
  }

  void readEvent() override {
    DataArray chunk = read();
    if (!chunk.empty()) {
      rxBuffer += chunk;
      received(chunk);
    }
  }
};

struct PkiBundle {
  TlsContext ca;
  TlsContext server;
  TlsContext client;
};

template <typename CaKeyGen, typename SrvKeyGen>
bool buildPkiBundle(PkiBundle &out, CaKeyGen &&genCaKey, SrvKeyGen &&genSrvKey, const std::string &cn = "localhost", const std::string &san = "DNS:localhost,IP:127.0.0.1") {
  if (!genCaKey(out.ca)) return false;
  if (!out.ca.generateCertificate({{"CN", "AsyncFw-Test-CA"}})) return false;
  if (!out.ca.verifyCertificate()) return false;

  if (!genSrvKey(out.server)) return false;
  DataArray csr = out.server.generateRequest({{"CN", cn}}, san);
  if (csr.empty()) return false;

  DataArray signedCert = out.ca.signRequest(csr);
  if (signedCert.empty()) return false;
  if (!out.server.setCertificate(signedCert)) return false;
  if (!out.server.verifyCertificate()) return false;
  out.server.setVerifyPeer(false);

  if (!out.client.appendTrusted(out.ca.certificate())) return false;
  out.client.setVerifyPeer(true);
  out.client.setVerifyName(cn);
  return true;
}

// ============================================================================
// Group A. TlsContext key generation, infoKey(), CSR & certificate signing
// ============================================================================

void test_tls_context_key_types() {
  lsNotice() << "=== Group A: TlsContext key types (RSA, ECDSA, Ed25519, Ed448) ===";

  // 1. RSA baseline
  {
    TlsContext ctx;
    EXPECT(ctx.empty());
    EXPECT(ctx.generateKey(2048));
    EXPECT(!ctx.empty());
    EXPECT(!ctx.key().empty());

    std::string kinfo = ctx.infoKey();
    EXPECT_MSG(!kinfo.empty(), "RSA infoKey() must not be empty");
    EXPECT_MSG(kinfo.find("2048 bit") != std::string::npos, "RSA infoKey() missing bit length: " + kinfo);
    EXPECT_MSG(TlsContext::infoKey(ctx.key()) == kinfo, "static infoKey(DataArray) mismatch for RSA");

    EXPECT(ctx.generateCertificate({{"CN", "RSA-Test"}}));
    EXPECT(ctx.verifyCertificate());
    EXPECT(ctx.commonName() == "RSA-Test");
    EXPECT(!ctx.infoCertificate().empty());
  }

  // 2. ECDSA curves (prime256v1 / P-256, secp384r1 / P-384)
  for (const std::string curve : {"prime256v1", "secp384r1"}) {
    TlsContext ca;
    EXPECT_MSG(ca.generateKey(curve), "generateKey failed for " + curve);
    EXPECT(!ca.key().empty());

    std::string kinfo = ca.infoKey();
    EXPECT_MSG(!kinfo.empty(), "ECDSA infoKey() empty for " + curve);
    EXPECT_MSG(kinfo.find(curve) != std::string::npos, "ECDSA infoKey() missing curve name '" + curve + "': " + kinfo);
    EXPECT_MSG(TlsContext::infoKey(ca.key()) == kinfo, "static infoKey(DataArray) mismatch for " + curve);

    EXPECT(ca.generateCertificate({{"CN", "CA-" + curve}}));
    EXPECT(ca.verifyCertificate());

    // Leaf CSR + CA signRequest + PEM reload roundtrip
    TlsContext leaf;
    EXPECT(leaf.generateKey(curve));
    DataArray csr = leaf.generateRequest({{"CN", "leaf-" + curve}}, "DNS:localhost,IP:127.0.0.1");
    EXPECT(!csr.empty());
    EXPECT(!TlsContext::infoRequest(csr).empty());

    DataArray cert = ca.signRequest(csr);
    EXPECT(!cert.empty());
    EXPECT(leaf.setCertificate(cert));
    EXPECT(leaf.verifyCertificate());
    EXPECT(leaf.commonName() == "leaf-" + curve);

    TlsContext reloaded;
    EXPECT(reloaded.setKey(leaf.key()));
    EXPECT(reloaded.setCertificate(leaf.certificate()));
    EXPECT(reloaded.verifyCertificate());
    EXPECT(reloaded.infoKey() == leaf.infoKey());
  }

  // 3. EdDSA (ED25519, ED448) — exercises signDigest() returning nullptr
  for (const std::string alg : {"ED25519", "ED448"}) {
    TlsContext ca;
    EXPECT_MSG(ca.generateKey(alg), "generateKey failed for " + alg);
    EXPECT(!ca.key().empty());

    std::string kinfo = ca.infoKey();
    EXPECT_MSG(!kinfo.empty(), "EdDSA infoKey() empty for " + alg);
    EXPECT_MSG(kinfo.find(alg) != std::string::npos, "EdDSA infoKey() missing algorithm '" + alg + "': " + kinfo);
    EXPECT_MSG(TlsContext::infoKey(ca.key()) == kinfo, "static infoKey(DataArray) mismatch for " + alg);

    EXPECT_MSG(ca.generateCertificate({{"CN", "CA-" + alg}}), "self-signed cert failed for " + alg);
    EXPECT(ca.verifyCertificate());

    TlsContext leaf;
    EXPECT(leaf.generateKey(alg));
    DataArray csr = leaf.generateRequest({{"CN", "leaf-" + alg}}, "DNS:localhost,IP:127.0.0.1");
    EXPECT_MSG(!csr.empty(), "generateRequest failed for " + alg);
    EXPECT(!TlsContext::infoRequest(csr).empty());

    DataArray cert = ca.signRequest(csr);
    EXPECT_MSG(!cert.empty(), "signRequest failed for " + alg);
    EXPECT(leaf.setCertificate(cert));
    EXPECT(leaf.verifyCertificate());
    EXPECT(leaf.commonName() == "leaf-" + alg);

    TlsContext reloaded;
    EXPECT(reloaded.setKey(leaf.key()));
    EXPECT(reloaded.setCertificate(leaf.certificate()));
    EXPECT(reloaded.verifyCertificate());
    EXPECT(reloaded.infoKey() == leaf.infoKey());
  }

  // 4. Negative: unknown curve/algorithm name
  {
    TlsContext bad;
    EXPECT(!bad.generateKey("not-a-valid-curve-name"));
    EXPECT(bad.empty());
  }
}

// ============================================================================
// Group B. End-to-end TLS Handshakes & Encrypted I/O
// ============================================================================

void runHandshakeRoundtrip(const std::string &label, PkiBundle &pki) {
  lsNotice() << "=== TLS Handshake roundtrip:" << label << "===";

  ListenSocket listener;
  std::unique_ptr<TlsPeerSocket> serverSocket;
  std::unique_ptr<TlsPeerSocket> clientSocket = std::make_unique<TlsPeerSocket>();

  AbstractThread::Waiter waiter;
  bool timedOut = false;
  bool roundtripOk = false;

  const DataArray pingPayload("ping-" + label);
  const DataArray pongPayload("pong-" + label);

  FunctionConnectionGuardList guards;

  guards += listener.incoming.connect([&](int fd, const std::string &, bool *accept) {
    serverSocket = std::make_unique<TlsPeerSocket>();
    serverSocket->setContext(pki.server);
    guards += serverSocket->received.connect([&](const DataArray &) {
      if (serverSocket->rxBuffer == pingPayload) { serverSocket->write(pongPayload); }
    });
    serverSocket->setDescriptor(fd);
    *accept = true;
  });

  EXPECT_MSG(listener.listen("127.0.0.1", 0), label + ": listener.listen failed");
  uint16_t port = listener.port();
  EXPECT(port > 0);
  clientSocket->setContext(pki.client);
  guards += clientSocket->activated.connect([&] { clientSocket->write(pingPayload); });
  guards += clientSocket->received.connect([&](const DataArray &) {
    if (clientSocket->rxBuffer == pongPayload) {
      roundtripOk = true;
      clientSocket->disconnect();
    }
  });
  guards += clientSocket->disconnected.connect([&] {
    if (waiter.waiting()) waiter.complete();
  });
  int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&] {
    timedOut = true;
    if (waiter.waiting()) waiter.complete();
  });
  EXPECT_MSG(clientSocket->connect("127.0.0.1", port), label + ": client.connect failed");
  waiter.wait();
  AbstractThread::current()->removeTimer(timeoutId);
  guards.clear();
  if (serverSocket) serverSocket->close();
  clientSocket->close();
  listener.close();
  EXPECT_MSG(!timedOut, label + ": handshake/roundtrip timed out");
  EXPECT_MSG(clientSocket->reachedActive, label + ": client never reached Active (error: " + clientSocket->lastErrorString + ")");
  EXPECT_MSG(serverSocket && serverSocket->reachedActive, label + ": server never reached Active");
  EXPECT_MSG(roundtripOk, label + ": decrypted echo payload mismatch");
}
void test_tls_handshake_ecdsa_and_eddsa() {
  // 1. Pure ECDSA P-256 chain
  {
    PkiBundle pki;
    EXPECT(buildPkiBundle(pki, [](TlsContext &c) { return c.generateKey("prime256v1"); }, [](TlsContext &c) { return c.generateKey("prime256v1"); }));
    runHandshakeRoundtrip("ECDSA-prime256v1", pki);
  }
  // 2. Pure ECDSA P-384 chain
  {
    PkiBundle pki;
    EXPECT(buildPkiBundle(pki, [](TlsContext &c) { return c.generateKey("secp384r1"); }, [](TlsContext &c) { return c.generateKey("secp384r1"); }));
    runHandshakeRoundtrip("ECDSA-secp384r1", pki);
  }
  // 3. Pure Ed25519 chain
  {
    PkiBundle pki;
    EXPECT(buildPkiBundle(pki, [](TlsContext &c) { return c.generateKey("ED25519"); }, [](TlsContext &c) { return c.generateKey("ED25519"); }));
    runHandshakeRoundtrip("Ed25519", pki);
  }
  // 4. Pure Ed448 chain
  {
    PkiBundle pki;
    EXPECT(buildPkiBundle(pki, [](TlsContext &c) { return c.generateKey("ED448"); }, [](TlsContext &c) { return c.generateKey("ED448"); }));
    runHandshakeRoundtrip("Ed448", pki);
  }
  // 5. Mixed PKI: Ed25519 Root CA signing ECDSA P-256 Server certificate
  {
    PkiBundle pki;
    EXPECT(buildPkiBundle(pki, [](TlsContext &c) { return c.generateKey("ED25519"); }, [](TlsContext &c) { return c.generateKey("prime256v1"); }));
    runHandshakeRoundtrip("Mixed-Ed25519CA-ECDSAServer", pki);
  }
}
void test_tls_handshake_verification_failure() {
  lsNotice() << "=== TLS Handshake negative: hostname & CA mismatch (Ed25519) ===";
  PkiBundle pki;
  EXPECT(buildPkiBundle(pki, [](TlsContext &c) { return c.generateKey("ED25519"); }, [](TlsContext &c) { return c.generateKey("ED25519"); }, "localhost", "DNS:localhost"));
  // Expect a different hostname so peer verification must reject the handshake
  pki.client.setVerifyName("wrong.example.org");
  ListenSocket listener;
  std::unique_ptr<TlsPeerSocket> serverSocket;
  std::unique_ptr<TlsPeerSocket> clientSocket = std::make_unique<TlsPeerSocket>();
  AbstractThread::Waiter waiter;
  bool timedOut = false;
  FunctionConnectionGuardList guards;
  guards += listener.incoming.connect([&](int fd, const std::string &, bool *accept) {
    serverSocket = std::make_unique<TlsPeerSocket>();
    serverSocket->setContext(pki.server);
    serverSocket->setDescriptor(fd);
    *accept = true;
  });
  EXPECT(listener.listen("127.0.0.1", 0));
  uint16_t port = listener.port();
  clientSocket->setContext(pki.client);
  guards += clientSocket->disconnected.connect([&] {
    if (waiter.waiting()) waiter.complete();
  });
  int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&] {
    timedOut = true;
    if (waiter.waiting()) waiter.complete();
  });
  EXPECT(clientSocket->connect("127.0.0.1", port));
  waiter.wait();
  AbstractThread::current()->removeTimer(timeoutId);
  guards.clear();
  if (serverSocket) serverSocket->close();
  clientSocket->close();
  listener.close();
  EXPECT_MSG(!timedOut, "negative handshake timed out");
  EXPECT_MSG(!clientSocket->reachedActive, "client must NOT reach Active on verifyName mismatch");
  EXPECT_MSG(clientSocket->reachedUnconnected, "client must settle to Unconnected");
  EXPECT_MSG(clientSocket->lastError == AbstractSocket::Activate, "expected Activate error on TLS verification failure");
}

// ============================================================================
// Group C. AbstractSocket write buffer drain during Connected handshake
// ============================================================================

void test_socket_handshake_write_buffer_drain() {
  lsNotice() << "=== AbstractSocket: write buffer drain during Connected state ===";

  class HandshakeProbeSocket : public AbstractSocket {
  public:
    HandshakeProbeSocket() : AbstractSocket(Network) {}

    FunctionConnector<>::Protected<HandshakeProbeSocket> activated;

    bool reachedActive = false;
    bool queuedInHandshake = false;
    int initialPendingWrite = 0;

  protected:
    void activateEvent() override {
      if (!handshakeStarted_) {
        handshakeStarted_ = true;
#ifndef _WIN32
        int sndbuf = 4096;
        ::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
#else
        int sndbuf = 4096;
        ::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf), sizeof(sndbuf));
#endif
        DataArray payload(256 * 1024, 'H');
        write_fd(payload.data(), payload.size());
        initialPendingWrite = pendingWrite();
        queuedInHandshake = (initialPendingWrite > 0);
      }
      if (pendingWrite() == 0) { AbstractSocket::activateEvent(); }
    }

    void writeEvent() override {
      if (state_ == Connected && pendingWrite() == 0) { AbstractSocket::activateEvent(); }
    }

    void stateEvent() override {
      if (state_ == Active) {
        reachedActive = true;
        activated();
        disconnect();
      }
    }

  private:
    bool handshakeStarted_ = false;
  };

  class HoldPeerSocket : public AbstractSocket {
  public:
    std::size_t totalRead = 0;
    void pauseRead() { thread_->modifyPollDescriptor(fd_, AbstractThread::PollNo); }
    void resumeRead() { thread_->modifyPollDescriptor(fd_, AbstractThread::PollIn); }
    FunctionConnector<>::Protected<HoldPeerSocket> disconnected;

  protected:
    void stateEvent() override {
      if (state_ == Unconnected) disconnected();
    }
    void readEvent() override { totalRead += read().size(); }
  };

  ListenSocket listener;
  std::unique_ptr<HoldPeerSocket> serverPeer;
  HandshakeProbeSocket clientSocket;

  AbstractThread::Waiter waiter;
  bool timedOut = false;

  FunctionConnectionGuardList guards;
  guards += listener.incoming.connect([&](int fd, const std::string &, bool *accept) {
    serverPeer = std::make_unique<HoldPeerSocket>();
    guards += serverPeer->disconnected.connect([&]() {
      if (waiter.waiting()) waiter.complete();
    });
    serverPeer->setDescriptor(fd);
    serverPeer->pauseRead();
    *accept = true;

    Timer::single(50, [&]() {
      if (serverPeer) serverPeer->resumeRead();
    });
  });

  EXPECT(listener.listen("127.0.0.1", 0));
  uint16_t port = listener.port();
  EXPECT(port > 0);

  int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&]() {
    timedOut = true;
    if (waiter.waiting()) waiter.complete();
  });

  EXPECT(clientSocket.connect("127.0.0.1", port));
  waiter.wait();
  AbstractThread::current()->removeTimer(timeoutId);
  guards.clear();

  if (serverPeer) serverPeer->close();
  clientSocket.close();
  listener.close();

  EXPECT_MSG(!timedOut, "handshake write buffer drain timed out (pendingWrite stuck in Connected state)");
  EXPECT_MSG(clientSocket.queuedInHandshake, "expected partial write to queue data in wda during handshake (pendingWrite=" + std::to_string(clientSocket.initialPendingWrite) + ")");
  EXPECT_MSG(clientSocket.reachedActive, "client never reached Active after draining handshake write buffer");
  EXPECT_MSG(serverPeer && serverPeer->totalRead == 256 * 1024, "server received " + std::to_string(serverPeer ? serverPeer->totalRead : 0) + " bytes (expected 262144)");
}

// ============================================================================
// Group D. TLS graceful shutdown sends close_notify before TCP FIN
// ============================================================================
//
// Regression for AbstractTlsSocket::disconnect() under USE_SSL_BIO_PAIR:
// SSL_shutdown() writes the TLS close_notify alert into private_.bio; without
// draining private_.bio into AbstractSocket::write_fd() before
// AbstractSocket::disconnect(), the peer only observes a bare TCP FIN and
// SSL_get_shutdown() lacks SSL_RECEIVED_SHUTDOWN.

void test_tls_shutdown_close_notify() {
  lsNotice() << "=== TLS graceful shutdown: close_notify delivery ===";

  PkiBundle pki;
  EXPECT(buildPkiBundle(pki, [](TlsContext &c) { return c.generateKey("prime256v1"); }, [](TlsContext &c) { return c.generateKey("prime256v1"); }));

  // Raw server socket using memory BIOs so we inspect every byte arriving
  // on the wire and verify OpenSSL decodes SSL_RECEIVED_SHUTDOWN.
  class RawTlsServerSocket : public AbstractSocket {
  public:
    explicit RawTlsServerSocket(SSL_CTX *ctx) {
      ssl_ = SSL_new(ctx);
      rbio_ = BIO_new(BIO_s_mem());
      wbio_ = BIO_new(BIO_s_mem());
      SSL_set_bio(ssl_, rbio_, wbio_);
      SSL_set_accept_state(ssl_);
    }
    ~RawTlsServerSocket() override {
      if (ssl_) SSL_free(ssl_);
    }

    FunctionConnector<>::Protected<RawTlsServerSocket> disconnected;
    bool handshakeDone = false;
    bool gotPayload = false;
    bool gotCloseNotify = false;

  protected:
    void flushOut() {
      int pending = BIO_ctrl_pending(wbio_);
      if (pending > 0) {
        DataArray out(pending);
        int n = BIO_read(wbio_, out.data(), pending);
        if (n > 0) write(out.data(), n);
      }
    }

    void readEvent() override {
      DataArray raw = read();
      if (raw.empty()) return;
      BIO_write(rbio_, raw.data(), raw.size());

      if (!handshakeDone) {
        int r = SSL_accept(ssl_);
        flushOut();
        if (r == 1) handshakeDone = true;
        return;
      }

      char buf[256];
      for (;;) {
        int n = SSL_read(ssl_, buf, sizeof(buf));
        if (n > 0) {
          if (std::string_view(buf, n) == "ping") gotPayload = true;
        } else {
          int err = SSL_get_error(ssl_, n);
          if (err == SSL_ERROR_ZERO_RETURN || (SSL_get_shutdown(ssl_) & SSL_RECEIVED_SHUTDOWN)) { gotCloseNotify = true; }
          break;
        }
      }
      flushOut();
    }

    void stateEvent() override {
      if (state_ == Unconnected) disconnected();
    }

  private:
    SSL *ssl_ = nullptr;
    BIO *rbio_ = nullptr;
    BIO *wbio_ = nullptr;
  };

  struct CtxAccess : TlsContext {
    using TlsContext::opensslCtx;
  };
  SSL_CTX *rawServerCtx = static_cast<CtxAccess &>(pki.server).opensslCtx();

  ListenSocket listener;
  std::unique_ptr<RawTlsServerSocket> serverSocket;
  std::unique_ptr<TlsPeerSocket> clientSocket = std::make_unique<TlsPeerSocket>();

  AbstractThread::Waiter waiter;
  bool timedOut = false;
  int settledCount = 0;
  auto onSettled = [&]() {
    if (++settledCount == 2 && waiter.waiting()) waiter.complete();
  };

  FunctionConnectionGuardList guards;

  guards += listener.incoming.connect([&](int fd, const std::string &, bool *accept) {
    serverSocket = std::make_unique<RawTlsServerSocket>(rawServerCtx);
    guards += serverSocket->disconnected.connect(onSettled);
    serverSocket->setDescriptor(fd);
    *accept = true;
  });

  EXPECT(listener.listen("127.0.0.1", 0));
  uint16_t port = listener.port();
  EXPECT(port > 0);

  clientSocket->setContext(pki.client);
  guards += clientSocket->activated.connect([&]() {
    clientSocket->write("ping");
    // Give the payload a tick to flush, then initiate graceful TLS disconnect().
    Timer::single(10, [&]() { clientSocket->disconnect(); });
  });
  guards += clientSocket->disconnected.connect(onSettled);

  int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&]() {
    timedOut = true;
    if (waiter.waiting()) waiter.complete();
  });

  EXPECT(clientSocket->connect("127.0.0.1", port));
  waiter.wait();
  AbstractThread::current()->removeTimer(timeoutId);
  guards.clear();

  const bool serverGotPayload = serverSocket && serverSocket->gotPayload;
  const bool serverGotCloseNotify = serverSocket && serverSocket->gotCloseNotify;

  if (serverSocket) serverSocket->close();
  clientSocket->close();
  listener.close();

  EXPECT_MSG(!timedOut, "TLS close_notify test timed out");
  EXPECT_MSG(serverGotPayload, "server did not receive encrypted payload before disconnect");
  EXPECT_MSG(serverGotCloseNotify, "server did not receive TLS close_notify alert before TCP FIN (USE_SSL_BIO_PAIR drain regression)");
}

// ============================================================================
// Group E. UniqueAny::take & AnyData::takeData
// ============================================================================
void test_unique_any_and_any_data_take() {
  lsNotice() << "=== UniqueAny::take & AnyData::takeData ===";
  // 1. UniqueAny::take<T>() moves value out and resets container
  {
    UniqueAny u = std::make_unique<int>(42);
    EXPECT(u.has_value());
    EXPECT(u.type() == typeid(std::unique_ptr<int>));

    // Mismatched type must throw std::bad_cast without resetting stored value
    bool threwWrongType = false;
    try {
      (void)u.take<std::string>();
    } catch (const std::bad_cast &) { threwWrongType = true; }
    EXPECT(threwWrongType);
    EXPECT(u.has_value());

    auto ptr = u.take<std::unique_ptr<int>>();
    EXPECT(ptr != nullptr && *ptr == 42);
    EXPECT(!u.has_value());
    EXPECT(u.type() == typeid(void));

    // Subsequent take/cast on emptied UniqueAny must throw std::bad_cast
    bool threwEmptyTake = false;
    try {
      (void)u.take<std::unique_ptr<int>>();
    } catch (const std::bad_cast &) { threwEmptyTake = true; }
    EXPECT(threwEmptyTake);
  }

  // 2. UniqueAnyData::setData & takeData<T>() copy/move counts and lifetime
  {
    std::atomic<int> alive {0};
    std::atomic<int> moves {0};
    struct Probe {
      std::atomic<int> *alive;
      std::atomic<int> *moves;
      int v;
      Probe(std::atomic<int> *a, std::atomic<int> *m, int val) : alive(a), moves(m), v(val) { ++(*alive); }
      Probe(const Probe &) = delete;
      Probe(Probe &&o) noexcept : alive(o.alive), moves(o.moves), v(o.v) {
        ++(*alive);
        ++(*moves);
      }
      ~Probe() { --(*alive); }
    };

    UniqueAnyData ud;
    ud.setData(Probe {&alive, &moves, 99});
    EXPECT(alive.load() == 1);
    EXPECT_MSG(moves.load() == 1, "UniqueAnyData::setData(prvalue) expected 1 move, got " + std::to_string(moves.load()));
    EXPECT(!ud.empty());

    {
      Probe extracted = ud.takeData<Probe>();
      EXPECT(extracted.v == 99);
      EXPECT(ud.empty());
      EXPECT(alive.load() == 1);  // inner node already destroyed
      EXPECT_MSG(moves.load() == 2, "UniqueAnyData::takeData expected +1 move, got " + std::to_string(moves.load()));
    }
    EXPECT(alive.load() == 0);
  }

  // 3. AnyData::setData & takeData<T>() (std::any storage) copy/move counts
  {
    std::atomic<int> alive {0};
    std::atomic<int> copies {0};
    std::atomic<int> moves {0};
    struct CopyMoveProbe {
      std::atomic<int> *alive;
      std::atomic<int> *copies;
      std::atomic<int> *moves;
      int v;
      CopyMoveProbe(std::atomic<int> *a, std::atomic<int> *c, std::atomic<int> *m, int val) : alive(a), copies(c), moves(m), v(val) { ++(*alive); }
      CopyMoveProbe(const CopyMoveProbe &o) : alive(o.alive), copies(o.copies), moves(o.moves), v(o.v) {
        ++(*alive);
        ++(*copies);
      }
      CopyMoveProbe(CopyMoveProbe &&o) noexcept : alive(o.alive), copies(o.copies), moves(o.moves), v(o.v) {
        ++(*alive);
        ++(*moves);
      }
      ~CopyMoveProbe() { --(*alive); }
    };

    {
      AnyData ad;
      // Direct prvalue construction into std::any (1 move, 0 copies)
      ad.setData(CopyMoveProbe {&alive, &copies, &moves, 77});
      EXPECT(alive.load() == 1);
      EXPECT_MSG(copies.load() == 0, "AnyData::setData(prvalue) expected 0 copies, got " + std::to_string(copies.load()));
      EXPECT_MSG(moves.load() == 1, "AnyData::setData(prvalue) expected 1 move, got " + std::to_string(moves.load()));

      // Direct lvalue copy into std::any (1 copy, 0 extra moves)
      CopyMoveProbe lv {&alive, &copies, &moves, 88};
      copies = 0;
      moves = 0;
      ad.setData(lv);
      EXPECT_MSG(copies.load() == 1, "AnyData::setData(lvalue) expected 1 copy, got " + std::to_string(copies.load()));
      EXPECT_MSG(moves.load() == 0, "AnyData::setData(lvalue) expected 0 moves, got " + std::to_string(moves.load()));

      CopyMoveProbe out = ad.takeData<CopyMoveProbe>();
      EXPECT(out.v == 88);
      EXPECT(ad.empty());
    }
    EXPECT(alive.load() == 0);

    AnyData ad(std::string("hello"));
    EXPECT(!ad.empty());

    bool threwBadAnyCast = false;
    try {
      (void)ad.takeData<int>();
    } catch (const std::bad_any_cast &) { threwBadAnyCast = true; }
    EXPECT(threwBadAnyCast);
    EXPECT(!ad.empty());

    std::string s = ad.takeData<std::string>();
    EXPECT(s == "hello");
    EXPECT(ad.empty());
  }
}

// ============================================================================
// Group F. LogStream::operator<< — zero-copy & overload resolution
// ============================================================================
struct LogCopyProbe {
  static inline int copies = 0;
  static inline int moves = 0;
  int value = 0;

  explicit LogCopyProbe(int v) : value(v) {}
  LogCopyProbe(const LogCopyProbe &o) : value(o.value) { ++copies; }
  LogCopyProbe(LogCopyProbe &&o) noexcept : value(o.value) { ++moves; }
  LogCopyProbe &operator=(const LogCopyProbe &) = default;
  LogCopyProbe &operator=(LogCopyProbe &&) = default;
};

[[maybe_unused]] std::ostream &operator<<(std::ostream &os, const LogCopyProbe &p) { return os << "Probe(" << p.value << ')'; }

void test_log_stream_zero_copy() {
  lsNotice() << "=== Group F: LogStream::operator<< zero-copy ===";

  std::string captured;
  static std::string *g_captured = nullptr;
  g_captured = &captured;

  auto prevSink = [](const LogStream::Message &m, uint8_t) {
    if (g_captured) *g_captured = m.string;
  };
  LogStream::setCompleted(prevSink);

  // 1. Lvalue and const lvalue must not copy
  {
    LogCopyProbe::copies = 0;
    LogCopyProbe::moves = 0;

    LogCopyProbe p {42};
    const LogCopyProbe cp {77};

    lsInfo() << p << cp;

    EXPECT_MSG(LogCopyProbe::copies == 0, "LogStream::operator<< copied object " + std::to_string(LogCopyProbe::copies) + " time(s) (expected 0)");
    EXPECT_MSG(LogCopyProbe::moves == 0, "LogStream::operator<< moved object " + std::to_string(LogCopyProbe::moves) + " time(s) (expected 0)");
    EXPECT_MSG(captured == "Probe(42) Probe(77)", "unexpected formatted output: '" + captured + "'");
  }

  // 2. Rvalue temporary must not copy or move
  {
    LogCopyProbe::copies = 0;
    LogCopyProbe::moves = 0;

    lsInfo() << LogCopyProbe {99};

    EXPECT_MSG(LogCopyProbe::copies == 0, "LogStream::operator<<(rvalue) copies=" + std::to_string(LogCopyProbe::copies) + " (expected 0)");
    EXPECT_MSG(LogCopyProbe::moves == 0, "LogStream::operator<<(rvalue) moves=" + std::to_string(LogCopyProbe::moves) + " (expected 0)");
    EXPECT_MSG(captured == "Probe(99)", "unexpected formatted output: '" + captured + "'");
  }

  // 3. Regression check: string literals (including empty ""), std::string, and uint8_t/int8_t
  {
    uint8_t u8 = 65;  // Must print "65", NOT 'A'
    int8_t i8 = -5;
    std::string emptyStr;
    const char buf[] = "arr";

    lsInfo() << "" << emptyStr << "lit" << buf << u8 << i8;
    EXPECT_MSG(captured == "\"\" \"\" lit arr 65 -5", "overload resolution regression in LogStream::operator<<: got '" + captured + "'");
  }

  LogStream::setCompleted(&log_output);
  g_captured = nullptr;
}

// ============================================================================
// Group G. DataArray operator+= & operator+ (lvalue / rvalue / zero-copy)
// ============================================================================
void test_data_array_concat_and_move() {
  lsNotice() << "=== Group G: DataArray operator+= & operator+ (lvalue / rvalue / zero-copy) ===";
  // 1. operator+=(DataArray &&): moving into empty DataArray transfers buffer pointer (zero-copy)
  {
    DataArray dst;
    DataArray src("0123456789abcdef0123456789abcdef");
    const uint8_t *srcPtr = src.data();

    dst += std::move(src);
    EXPECT_MSG(dst.data() == srcPtr, "empty dst += rvalue must adopt buffer pointer without reallocation");
    EXPECT(dst == DataArray("0123456789abcdef0123456789abcdef"));
  }

  // 2. operator+=(DataArray &&): moving empty rvalue into non-empty dst preserves dst capacity/pointer
  {
    DataArray dst;
    dst.reserve(64);
    dst += "hello";
    const uint8_t *dstPtr = dst.data();
    const std::size_t dstCap = dst.capacity();

    DataArray emptySrc;
    dst += std::move(emptySrc);
    EXPECT(dst.data() == dstPtr);
    EXPECT(dst.capacity() == dstCap);
    EXPECT(dst == DataArray("hello"));
  }

  // 3. operator+=(DataArray &&) & operator+=(DataArrayView) & implicit conversions (no overload ambiguity)
  {
    DataArray dst("head:");
    DataArray tail("tail");
    dst += std::move(tail);
    dst += DataArrayView("-view");
    dst += "-cstr";
    dst += std::string("-str");
    dst += '!';
    EXPECT(dst == DataArray("head:tail-view-cstr-str!"));
  }

  // 4. operator+ ref-qualified overloads: rvalue left operand reuses buffer in-place
  {
    DataArray a;
    a.reserve(128);
    a += "start";
    const uint8_t *aPtr = a.data();

    DataArray b("0123456789abcdef0123456789abcdef");
    const uint8_t *bPtr = b.data();

    // rvalue + view + char + rvalue
    DataArray res = std::move(a) + DataArrayView("-mid-") + 'X' + DataArray("-end");
    EXPECT_MSG(res.data() == aPtr, "rvalue chain must reuse pre-allocated left buffer");
    EXPECT(res == DataArray("start-mid-X-end"));

    // empty lvalue + rvalue adopts rvalue buffer
    DataArray emptyLeft;
    DataArray adopted = emptyLeft + std::move(b);
    EXPECT_MSG(adopted.data() == bPtr, "empty lvalue + rvalue must adopt right buffer");
    EXPECT(adopted == DataArray("0123456789abcdef0123456789abcdef"));

    // non-empty lvalue + rvalue keeps lvalue intact
    DataArray left("L:");
    DataArray combined = left + DataArray("R");
    EXPECT(left == DataArray("L:"));
    EXPECT(combined == DataArray("L:R"));
  }
}

// ============================================================================
// Group H. AbstractSocket: DATA + FIN arriving before first connect() poll
// ============================================================================
//
// Regression for AbstractSocket::connect() registering only PollOut instead of
// PollIn | PollOut: when the server (on a separate thread) accepts, sends
// data, and immediately shuts down its write half (FIN / POLLRDHUP) before
// the client's event loop polls connect(), io_uring / edge-triggered epoll
// masks out POLLIN if PollIn was not requested, closing the socket via 0x2000
// before readEvent() drains the buffered payload.
void test_socket_connect_early_data_and_fin() {
  lsNotice() << "=== Group H: AbstractSocket early DATA + FIN on connect ===";

  class EarlyFinClient : public AbstractSocket {
  public:
    FunctionConnector<>::Protected<EarlyFinClient> disconnected;
    DataArray rxBuffer;
    bool reachedActive = false;

  protected:
    void stateEvent() override {
      if (state_ == Active) reachedActive = true;
      else if (state_ == Unconnected) disconnected();
    }
    void readEvent() override { rxBuffer += read(); }
  };

  Thread serverThread("early-fin-server");
  serverThread.start();

  ListenSocket *listener = nullptr;
  uint16_t port = 0;
  int acceptedFd = -1;
  std::atomic<bool> serverSentFin {false};
  const DataArray expectedPayload("early-payload-before-fin");

  FunctionConnectionGuard acceptGuard;
  serverThread.invoke([&]() {
    listener = new ListenSocket;
    acceptGuard = listener->incoming.connect([&](int fd, const std::string &, bool *accept) {
      acceptedFd = fd;
#ifndef _WIN32
      (void)!::send(fd, reinterpret_cast<const char *>(expectedPayload.data()), expectedPayload.size(), 0);
      ::shutdown(fd, SHUT_WR);
#else
      ::send(fd, reinterpret_cast<const char *>(expectedPayload.data()), static_cast<int>(expectedPayload.size()), 0);
      ::shutdown(fd, SD_SEND);
#endif
      serverSentFin.store(true, std::memory_order_release);
      *accept = true;
    });
    if (listener->listen("127.0.0.1", 0)) port = listener->port();
  }, true);

  EXPECT(listener != nullptr && port > 0);

  EarlyFinClient client;
  AbstractThread::Waiter waiter;
  bool timedOut = false;

  FunctionConnectionGuardList guards;
  guards += client.disconnected.connect([&]() {
    if (waiter.waiting()) waiter.complete();
  });

  int timeoutId = AbstractThread::current()->appendTimerTask(3000, [&]() {
    timedOut = true;
    if (waiter.waiting()) waiter.complete();
  });

  EXPECT(client.connect("127.0.0.1", port));
  // Hold the client's event loop until the server thread has accepted, sent
  // the payload, and issued FIN — ensuring POLLOUT | POLLIN | POLLRDHUP
  // arrive together on the very first connect() poll.
  while (!serverSentFin.load(std::memory_order_acquire)) std::this_thread::yield();
  std::this_thread::sleep_for(std::chrono::milliseconds(5));

  waiter.wait();
  AbstractThread::current()->removeTimer(timeoutId);
  guards.clear();

  client.close();
  serverThread.invoke([&]() {
    acceptGuard = {};
#ifndef _WIN32
    if (acceptedFd >= 0) ::close(acceptedFd);
#else
    if (acceptedFd >= 0) ::closesocket(acceptedFd);
#endif
    if (listener) {
      listener->close();
      delete listener;
    }
  }, true);
  serverThread.quit();
  serverThread.waitFinished();

  EXPECT_MSG(!timedOut, "early DATA + FIN test timed out");
  EXPECT_MSG(client.reachedActive, "client did not transition through Active before closing");
  EXPECT_MSG(client.rxBuffer == expectedPayload, "client lost data sent before FIN (got " + std::to_string(client.rxBuffer.size()) + " bytes, expected " + std::to_string(expectedPayload.size()) + ")");
}

}  // namespace

// ============================================================================
// main
// ============================================================================
int main(int, char **) {
  LogStream::setCompleted(&log_output);
  Thread tst_thread("Core2-test");
  tst_thread.invoke([&] {
    test_tls_context_key_types();
    test_tls_handshake_ecdsa_and_eddsa();
    test_tls_handshake_verification_failure();
    test_socket_handshake_write_buffer_drain();
    test_tls_shutdown_close_notify();
    test_unique_any_and_any_data_take();
    test_socket_connect_early_data_and_fin();
    tst_thread.quit();
  });
  test_log_stream_zero_copy();
  test_data_array_concat_and_move();
  tst_thread.start();
  tst_thread.waitFinished();
  if (g_failed.load()) {
    lsError() << LogStream::Color::Red << "core2: " << g_failed.load() << '/' << g_total.load() << " checks failed";
    return 1;
  }
  lsNotice() << "core2: " << g_total.load() << " checks passed";
  return 0;
}
