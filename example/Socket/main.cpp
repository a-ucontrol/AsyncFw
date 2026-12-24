/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

//! [snippet]
#include <AsyncFw/AbstractTlsSocket>
#include <AsyncFw/ListenSocket>
#include <AsyncFw/TlsContext>
#include <AsyncFw/Coroutine>
#include <AsyncFw/MainThread>
#include <AsyncFw/LogStream>

class TlsEchoSocket : public AsyncFw::AbstractTlsSocket {
public:
  TlsEchoSocket() = default;

  void setServerMode(bool server) { server_ = server; }

  AsyncFw::CoroutineAwait<void> coConnect(const std::string &address, uint16_t port) {
    return AsyncFw::CoroutineAwait<void>([this, address, port](AsyncFw::CoroutineHandle _h) {
      h_ = _h;
      connect(address, port);
    });
  }

  AsyncFw::CoroutineAwait<AsyncFw::DataArray> coRead() {
    return AsyncFw::CoroutineAwait<AsyncFw::DataArray>([this](AsyncFw::CoroutineHandle _h) {
      if (!rxBuffer_.empty()) {
        _h.promise().setData(std::move(rxBuffer_));
        rxBuffer_.clear();
        _h.resume();
        return;
      }
      readHandle_ = _h;
    });
  }

  AsyncFw::CoroutineAwait<void> coDisconnect() {
    return AsyncFw::CoroutineAwait<void>([this](AsyncFw::CoroutineHandle _h) {
      disconnect();
      disconnectHandle_ = _h;
    });
  }

  Error error() const { return error_; }
  std::string errorString() const { return errorString_; }

protected:
  void stateEvent() override {
    logDebug() << (server_ ? "Server" : "Client") << "state:" << static_cast<int>(state_);
    if (state_ == Active) {
      if (h_) {
        h_.promise().resume_queued();
        h_ = {};
      }
    } else if (state_ == Unconnected) {
      if (error() != None && error() != Closed) logError() << errorString();
      if (h_) {
        h_.promise().resume_queued();
        h_ = {};
      }
      if (readHandle_) {
        readHandle_.promise().setData(AsyncFw::DataArray {});
        readHandle_.promise().resume_queued();
        readHandle_ = {};
      } else if (disconnectHandle_) {
        disconnectHandle_.promise().resume_queued();
        disconnectHandle_ = {};
      }
      if (server_) destroy();
    }
  }

  void readEvent() override {
    AsyncFw::DataArray _da = read();
    if (_da.empty()) return;
    if (server_) {
      logInfo() << "Server received:" << _da;
      write(_da);
      return;
    }
    if (readHandle_) {
      readHandle_.promise().setData(std::move(_da));
      readHandle_.promise().resume_queued();
      readHandle_ = {};
    } else {
      rxBuffer_ += _da;
    }
  }

private:
  bool server_ = false;
  AsyncFw::CoroutineHandle h_;
  AsyncFw::CoroutineHandle readHandle_;
  AsyncFw::CoroutineHandle disconnectHandle_;
  AsyncFw::DataArray rxBuffer_;
};

int main(int, char **) {
  // 1. Prepare self-signed TLS credentials for local server and client
  AsyncFw::TlsContext srvCtx;
  srvCtx.generateKey(2048);
  srvCtx.generateCertificate({{"CN", "localhost"}}, "DNS:localhost,IP:127.0.0.1");
  srvCtx.setVerifyPeer(false);

  AsyncFw::TlsContext cliCtx;
  cliCtx.appendTrusted(srvCtx.certificate());
  cliCtx.setVerifyName("localhost");

  // 2. Start local TLS echo server
  AsyncFw::ListenSocket listener;
  listener.incoming.connect([&srvCtx](int fd, const std::string &address, bool *accept) {
    logInfo() << "Incoming connection from" << address;
    auto *peer = new TlsEchoSocket();
    peer->setServerMode(true);
    peer->setContext(srvCtx);
    peer->setDescriptor(fd);
    *accept = true;
  });

  if (!listener.listen("127.0.0.1", 10443)) {
    logError("Listen failed");
    return -1;
  }

  // 3. Connect client via C++20 coroutine, exchange encrypted message, and exit
  TlsEchoSocket client;
  client.setContext(cliCtx);

  auto clientTask = [&client]() -> AsyncFw::CoroutineTask<> {
    co_await client.coConnect("127.0.0.1", 10443);
    if (client.error() != AsyncFw::AbstractSocket::None) {
      AsyncFw::MainThread::exit(-1);
      co_return;
    }

    client.write("Hello over TLS!");
    AsyncFw::DataArray reply = co_await client.coRead();
    logNotice() << "Client received echo:" << reply;

    co_await client.coDisconnect();
    AsyncFw::MainThread::exit(reply == AsyncFw::DataArray("Hello over TLS!") ? 0 : -1);
  };
  clientTask();

  logNotice() << "Start Application";
  int ret = AsyncFw::MainThread::exec();
  logNotice() << "End Application" << ret;
  return ret;
}
//! [snippet]
