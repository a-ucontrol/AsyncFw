/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <algorithm>
#include "core/Thread.h"
#include "core/LogStream.h"
#include "HttpSocket.h"

#include "llm/websocket.hpp"

#ifdef EXTEND_SOCKET_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "core/extend_trace.hpp"

#define SOCKET_WRITE_SIZE (1024 * 16)

using namespace AsyncFw;

struct HttpSocket::Private {
  enum class WsMode : uint8_t { None, Server, ClientHandshaking, Client };
  DataArray received;
  File file;
  int progress;
  std::size_t headerSize;
  std::size_t contentLength = std::string::npos;
  int idleTimeout = 10000;
  std::size_t maxReadSize = 16 * 1024 * 1024;
  int tid = -1;
  bool full = false;

  DataArray wsBuffer_;
  std::string wsExpectedAccept_;
  WsMode wsMode_ = WsMode::None;
};

struct HttpSocket::Request::Private {
  std::string path = "/";
};

void HttpSocket::HttpData::setContent(const DataArray &ba) {
  content_ = ba;
  contentLength_ = ba.size();
}

HttpSocket::Request::Request(Method method, const std::string &path) : private_(*new Private()) {
  method_ = method;
  private_.path = path.empty() ? "/" : path;
}

HttpSocket::Request::~Request() { delete &private_; }

void HttpSocket::Request::send(HttpSocket *socket) {
  DataArray _da;
  switch (method_) {
    case Method::Get: _da += "GET"; break;
    case Method::Put: _da += "PUT"; break;
    case Method::Delete: _da += "DELETE"; break;
    case Method::Post: _da += "POST"; break;
    case Method::Head: _da += "HEAD"; break;
    case Method::Options: _da += "OPTIONS"; break;
    case Method::Patch: _da += "PATCH"; break;
    case Method::Connect: _da += "CONNECT"; break;
    case Method::Trace: _da += "TRACE"; break;
    default: lsError() << "unknown method" << (int)method_; return;
  }
  _da += ' ' + private_.path + " HTTP/" + version_ + "\r\n";
  for (auto &item : header_items_) { _da += item + "\r\n"; }
  _da += "\r\n";
  socket->write(_da);
  if (!content().empty()) _da += content_;
}

HttpSocket *HttpSocket::create(AsyncFw::Thread *_t) {
  HttpSocket *_s;
  if (_t) _t->invoke([&_s]() { _s = new HttpSocket(); }, true);
  else { _s = new HttpSocket(); }
  return _s;
}

HttpSocket::HttpSocket() : AbstractTlsSocket(), private_(*new Private()) { lsTrace(); }

HttpSocket::~HttpSocket() {
  delete &private_;
  lsTrace();
}

void HttpSocket::stateEvent() {
  lsTrace() << *this << LogStream::Color::DarkMagenta << "state:" << static_cast<int>(state_);
  if (state_ == Unconnected) {
    if (private_.wsMode_ != Private::WsMode::None) {
      private_.wsBuffer_.clear();
      private_.wsExpectedAccept_.clear();
      private_.wsMode_ = Private::WsMode::None;
    }
    if (private_.tid != -1) {
      thread_->removeTimer(private_.tid);
      private_.tid = -1;
    }
    if (!private_.full && !private_.received.empty()) {
      private_.full = true;
      received(private_.received);
    }
  } else if (state_ == State::Active) {
    if (private_.tid != -1) thread_->modifyTimer(private_.tid, private_.idleTimeout);
  }
  stateChanged(state_);
}

void HttpSocket::activateEvent() {
  AbstractTlsSocket::activateEvent();
  if (private_.tid != -1 || private_.idleTimeout <= 0 || (state_ != State::Connected && state_ != State::Active)) return;
  private_.tid = thread_->appendTimerTask(private_.idleTimeout, [this]() {
    lsTrace() << LogStream::Color::DarkRed << "close by timeout";
    thread_->removeTimer(private_.tid);
    private_.tid = -1;
    close();
  });
}

void HttpSocket::readEvent() {
  trace();
  if (private_.full) clearReceived();

  if (ws()) {
    if (private_.tid != -1) thread_->modifyTimer(private_.tid, private_.idleTimeout);
    DataArray _da = read();
    if (_da.empty()) return;
    private_.wsBuffer_ += _da;
    const bool isServer = (private_.wsMode_ == Private::WsMode::Server);
    while (!private_.wsBuffer_.empty()) {
      auto res = llm::websocket::parseFrame(private_.wsBuffer_.view(), isServer, private_.maxReadSize);
      if (res.status == llm::websocket::FrameStatus::Incomplete) break;
      if (res.status == llm::websocket::FrameStatus::Error || res.status == llm::websocket::FrameStatus::Close) {
        disconnect();
        return;
      }
      private_.wsBuffer_.erase(private_.wsBuffer_.begin(), private_.wsBuffer_.begin() + res.consumed);
      if (res.status == llm::websocket::FrameStatus::Ping) {
        DataArray pong;
        llm::websocket::makeFrame(llm::websocket::Opcode::Pong, res.payload.data(), res.payload.size(), &pong, !isServer);
        write(pong);
      } else if (res.status == llm::websocket::FrameStatus::Text || res.status == llm::websocket::FrameStatus::Binary) {
        webSocketReceived(res.payload, res.status == llm::websocket::FrameStatus::Binary);
        if (state_ != Active) return;
      }
    }
    return;
  }

  AsyncFw::DataArray &_da = peek();
  if (private_.received.size() + _da.size() > private_.maxReadSize) {
    lsWarning() << "read size limit exceeded:" << private_.received.size() + _da.size() << ">" << private_.maxReadSize;
    setErrorString("Read size limit exceeded");
    disconnect();
    return;
  }

  if (private_.tid != -1) thread_->modifyTimer(private_.tid, private_.idleTimeout);

  if (private_.received.empty()) {
    std::size_t i = _da.view().find("\r\n\r\n");
    if (i == std::string::npos) return;

    private_.headerSize = i;

    private_.received += read(private_.headerSize + 4);  // received_ contains only the header section here

    if (private_.wsMode_ == Private::WsMode::ClientHandshaking) {
      if (!llm::websocket::verifyServerHandshake(private_.received.view(), private_.wsExpectedAccept_)) {
        lsWarning("WebSocket server handshake failed");
        private_.wsMode_ = Private::WsMode::None;
        private_.wsExpectedAccept_.clear();
        disconnect();
        return;
      }
      private_.wsMode_ = Private::WsMode::Client;
      private_.wsExpectedAccept_.clear();
      clearReceived();
      webSocketConnected();
      // If the server sent the first frame in the same TCP packet as the 101 response:
      if (state_ == Active && pendingRead() > 0) readEvent();
      return;
    }

    std::size_t j;
    std::string _lc;
    _lc.resize(private_.received.size());
    std::transform(private_.received.begin(), private_.received.begin() + private_.received.size(), _lc.begin(), [](unsigned char c) { return std::tolower(c); });
    if ((i = _lc.find("content-length:")) != std::string::npos) {
      if (_lc.find("transfer-encoding:") != std::string::npos) {
        lsWarning("both Content-Length and Transfer-Encoding present");
        disconnect();
        return;
      }
      if ((j = private_.received.view().find("\r\n", i + 15)) == std::string::npos) {
        lsWarning("malformed content-length header");
        disconnect();
        return;
      }
      std::size_t k = i + 15;
      while (k < j && (private_.received[k] == ' ' || private_.received[k] == '\t')) ++k;
      std::size_t value = 0;
      if (k == j) {
        lsWarning("empty content-length value");
        disconnect();
        return;
      }
      for (; k < j; ++k) {
        uint8_t c = private_.received[k];
        if (c < '0' || c > '9') {
          lsWarning("invalid content-length value");
          disconnect();
          return;
        }
        if (value > (std::numeric_limits<std::size_t>::max() - static_cast<std::size_t>(c - '0')) / 10) {
          lsWarning("content-length overflow");
          disconnect();
          return;
        }
        value = value * 10 + static_cast<std::size_t>(c - '0');
      }
      if (private_.received.size() + value > private_.maxReadSize) {
        lsWarning() << "content-length exceeds maxReadSize:" << private_.received.size() + value << ">" << private_.maxReadSize;
        setErrorString("Payload too large");
        disconnect();
        return;
      }
      private_.contentLength = value;
      if (private_.contentLength == 0) {
        private_.full = true;
        received(private_.received);
        return;
      }
    } else if ((i = _lc.find("transfer-encoding:")) != std::string::npos) {
      if ((j = private_.received.view().find("\r\n", i + 18)) != std::string::npos) {
        std::string str(_lc.begin() + i + 18, _lc.begin() + j);
        if (str.find("chunked") == std::string::npos) {
          lsWarning("error http read");
          disconnect();
          return;
        }
      }
    } else if (_da.empty()) {
      private_.full = true;
      received(private_.received);
      return;
    } else {
      lsDebug() << LogStream::Color::Blue << "error http read" << _da.size() << private_.received.size();
      disconnect();
      return;
    }
  }

  if (private_.contentLength != std::string::npos) {
    private_.received += _da;
    _da.clear();
    std::size_t _l = private_.received.size() - private_.headerSize - 4;
    if (_l < private_.contentLength) return;
    if (_l > private_.contentLength) {
      lsWarning() << "unexpected data after body:" << _l << "bytes, expected" << private_.contentLength << "(" << peerAddress() << ":" << peerPort() << ")";
      private_.contentLength = std::string::npos;
      disconnect();
      return;
    }
    private_.contentLength = std::string::npos;
    private_.full = true;
    received(private_.received);
    return;
  }

  for (;;) {
    std::size_t _s = _da.view().find("\r\n");
    if (_s == std::string::npos) {
      if (_da.size() > 64) {
        lsWarning("chunk header too long");
        disconnect();
      }
      return;
    }
    std::string str(_da.begin(), _da.begin() + _s);

    std::stringstream _stream;
    _stream << str;
    int _n = 0;
    _stream >> std::hex >> _n;

    if (_stream.fail() || _n < 0) {
      lsWarning("error chunk size");
      disconnect();
      return;
    }

    if (_n == 0) {
      _da.clear();
      private_.full = true;
      received(private_.received);
      return;
    }

    if (_da.size() < _n + _s + 4) return;
    _da.erase(_da.begin(), _da.begin() + _s + 2);
    private_.received += read(_n);
    _da.erase(_da.begin(), _da.begin() + 2);

    lsTrace() << "read:" << _n;
  }
}

void HttpSocket::writeEvent() {
  trace();
  if (private_.tid != -1) thread_->modifyTimer(private_.tid, private_.idleTimeout);
  if (private_.full) clearReceived();
  if (pendingWrite() >= SOCKET_WRITE_SIZE) return;
  if (private_.file.isOpen()) {
    DataArray da = private_.file.read(SOCKET_WRITE_SIZE / 2);
    if (!da.empty()) write(da);
    da = private_.file.read(SOCKET_WRITE_SIZE / 2);
    if (!da.empty()) write(da);
    std::streamsize _p = private_.file.tellg();
    std::size_t _s = private_.file.size();
    if (_p != -1 && _s > 0 && _s != std::numeric_limits<std::size_t>::max()) {
      int p = _p * 100 / _s;
      if (private_.progress != p) progress(private_.progress = p);
    }
    if (static_cast<std::size_t>(_p) == _s || private_.file.fail()) {
      private_.file.close();
      if (connectionClose || private_.file.fail()) disconnect();
    }
    return;
  }
  writeContent();
}

bool HttpSocket::connect(const std::string &address, uint16_t port) {
  bool _r = false;
  thread_->invoke([this, address, port, &_r]() { _r = AbstractTlsSocket::connect(address, port); }, true);
  return _r;
}

void HttpSocket::disconnect() {
  thread_->invoke([this]() { AbstractTlsSocket::disconnect(); });
}

void HttpSocket::close() {
  thread_->invoke([this]() { AbstractTlsSocket::close(); });
}

void HttpSocket::destroy() {
  thread_->invoke([this]() { AbstractTlsSocket::destroy(); });
}

DataArrayView HttpSocket::header() { return private_.received.view(0, private_.headerSize); }

DataArrayView HttpSocket::content() { return private_.received.view(private_.headerSize + 4); }

void HttpSocket::clearReceived() {
  private_.received.clear();
  private_.full = false;
  private_.contentLength = std::string::npos;
  lsTrace();
}

void HttpSocket::sendFile(const std::string &fn) {
  if (private_.file.isOpen()) {
    lsError() << "file already opened:" << fn;
    return;
  }
  private_.file.open(fn, std::ios::binary | std::ios::in);
  if (private_.file.fail()) {
    lsError() << "error open file:" << fn;
    return;
  }
  progress(0);
  private_.progress = 0;
  writeEvent();
}

void HttpSocket::setIdleTimeout(int timeout) { private_.idleTimeout = timeout; }

void HttpSocket::setMaxReadSize(std::size_t size) { private_.maxReadSize = size; }

int HttpSocket::makeWebSocketFrame(const DataArray &_da, DataArray *_f, bool bin, bool mask) {
  auto op = bin ? llm::websocket::Opcode::Binary : llm::websocket::Opcode::Text;
  return llm::websocket::makeFrame(op, _da.data(), _da.size(), _f, mask);
}

bool HttpSocket::ws() const { return private_.wsMode_ == Private::WsMode::Server || private_.wsMode_ == Private::WsMode::Client; }

bool HttpSocket::webSocketUpgrade(const std::string &path, const std::string &host, const std::vector<std::string> &headers) {
  if (state_ != Active || private_.wsMode_ != Private::WsMode::None) return false;
  llm::websocket::ClientHandshake hs;
  if (!llm::websocket::makeClientHandshake(path, host, headers, &hs)) return false;
  private_.wsExpectedAccept_ = std::move(hs.expectedAccept);
  private_.wsMode_ = Private::WsMode::ClientHandshaking;
  return write(hs.request) > 0;
}

bool HttpSocket::switchingProtocols(const std::string_view &request) {
  if (private_.wsMode_ != Private::WsMode::None) return false;
  std::string answer;
  if (!llm::websocket::parseClientHandshake(request, &answer)) return false;
  private_.wsMode_ = Private::WsMode::Server;
  write(answer);
  return true;
}

bool HttpSocket::webSocketSend(const DataArray &data, bool bin) {
  if (!ws() || state_ != Active) return false;
  DataArray _out;
  if (HttpSocket::makeWebSocketFrame(data, &_out, bin, private_.wsMode_ == Private::WsMode::Client) <= 0) return false;
  return write(_out) > 0;
}

namespace AsyncFw {
LogStream &operator<<(LogStream &log, const HttpSocket &s) { return log << static_cast<const AbstractTlsSocket &>(s) << s.private_.full; }
}  // namespace AsyncFw
