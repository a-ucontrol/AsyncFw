/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include "core/endian.hpp"
#include "core/DataArray.h"
#include "core/TlsContext.h"
#include "core/LogStream.h"
#include "core/Thread.h"
#include "DataArraySocket.h"
#include <cstring>

#if defined CHECK_EXECUTION_THREAD
  #define checkCurrentThread() \
    if (AbstractThread::current() != thread_) lsError() << "executed from different thread"
  #define checkDifferentThread() \
    if (AbstractThread::current() == thread_) lsError() << "executed from own thread"
#else
  #define checkCurrentThread()
  #define checkDifferentThread()
#endif

#ifdef EXTEND_SOCKET_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "core/extend_trace.hpp"

using namespace AsyncFw;

struct DataArraySocket::Private {
  int sslConnection = 0;
  DataArray *receiveByteArray = nullptr;

  // 0x01 — transient error marker: set before disconnect() on error, cleared inside disconnect() (prevents setting 0x08)
  // 0x02 — waiting for keep-alive response
  // 0x04 — connection attempt timer active (set when initiating connect)
  // 0x08 — explicit user disconnect: persists until stateEvent(Unconnected) to suppress auto-reconnect; also guards against re-entry into disconnect()
  // 0x80 — keep-alive response timeout enabled
  uint8_t flags = 0;

  int maxReadBuffers = 16;
  int maxReadSize = 1024 * 1024;
  int maxWriteBuffers = 16;
  int maxWriteSize = 1024 * 1024;
  int waitForConnectTimeout = 0;
  int reconnectTimeout = 0;
  int readTimeout = 0;
  int waitForEncryptionTimeout = 10000;
  int waitKeepAliveResponseTimeout = 0;
  uint32_t readSize = 0;
  uint32_t readId = 0;
  uint16_t port = 0;
  std::string address;

  std::string errorString;

  int writeBuffers = 0;
  int tid = -1;

  struct ReceiveStats {
    std::atomic<int> count;
    std::atomic<int> size;
  };
  std::shared_ptr<ReceiveStats> receiveStats = std::make_shared<ReceiveStats>();

  std::atomic<AbstractSocket::State> state {AbstractSocket::State::Unconnected};
};

DataArraySocket::DataArraySocket() : AbstractTlsSocket(), private_(*new Private()) { trace(); }

DataArraySocket::~DataArraySocket() {
  if (thread_) removeTimer();
  delete &private_;
  trace();
}

void DataArraySocket::startTimer(int _ms) {
  if (private_.tid < 0) private_.tid = thread_->appendTimerTask(_ms, [this]() { timerEvent(); });
  else thread_->modifyTimer(private_.tid, _ms);
}

void DataArraySocket::removeTimer() {
  if (private_.tid >= 0) {
    thread_->removeTimer(private_.tid);
    private_.tid = -1;
  }
}

void DataArraySocket::stateEvent() {
  trace() << static_cast<int>(state_);
  private_.state.store(state_, std::memory_order_relaxed);
  if (state_ == State::Connected) {
    if (private_.flags & 0x04) {
      private_.flags &= ~0x04;
      if (private_.sslConnection) {
        startTimer(private_.waitForEncryptionTimeout);
        lsDebug() << "client wait for encrypted" << private_.waitForEncryptionTimeout;
      }
    }
    return;
  } else if (state_ == AbstractSocket::State::Active) {
    if (private_.sslConnection) private_.sslConnection = 4;
    private_.flags &= ~0x08;
    if (private_.readTimeout > 0) startTimer(private_.readTimeout);
    else if (private_.reconnectTimeout > 0) { removeTimer(); }
  } else if (state_ == AbstractSocket::State::Unconnected) {
    if (!(private_.flags & 0x08)) {
      if (private_.reconnectTimeout > 0) startTimer(private_.reconnectTimeout);
      else if (private_.readTimeout > 0) { removeTimer(); }
    }
    private_.writeBuffers = 0;
    private_.readSize = 0;
    if (private_.receiveByteArray) {
      delete private_.receiveByteArray;
      private_.receiveByteArray = nullptr;
      lsWarning("disconnected while receive");
    }
    lsTrace() << LogStream::Blue << "socket unconnected (" + peerString() + ')';
  } else if (state_ == AbstractSocket::State::Connecting) return;

  stateChanged(state_);
}

void DataArraySocket::timerEvent() {
  removeTimer();
  if (state_ == AbstractSocket::State::Active) {
    // Strict equality (== 0x80): if 0x02 is already set (waiting for keep-alive reply), fall through to disconnect.
    if (private_.sslConnection != 3 && private_.flags == 0x80 && private_.readTimeout > 0) {
      sendKeepAlive(true);
    } else {
      std::string e;
      if (private_.sslConnection == 3) e = "Error wait encryption";
      else e = (private_.flags & 0x02) ? "Connection lost" : "Read timeout";
      e += " (" + peerString() + ')';
      setErrorString(e);
      private_.flags |= 0x01;
      disconnect();
    }
  } else if (state_ == AbstractSocket::State::Unconnected) {
    if (private_.reconnectTimeout > 0) connectToHost();
  } else {
    std::string e;
    if (state_ == State::Connecting) {
      e = "Timeout while connecting";
    } else if (state_ == State::Connected) {
      e = "Timeout while wait encryption";
    } else {
      e = "Unknown timeout";
      lsError("unknown timeout (" + peerString() + ')');
    }

    private_.flags |= 0x01;
    disconnect();
    e += " (" + peerString() + ')';
    setErrorString(e);
  }
}

void DataArraySocket::sendKeepAlive(bool request) {
  if (state_ != AbstractSocket::State::Active) {
    lsWarning("tried transmit keep alive to inactive socket");
    return;
  }
  uint64_t ka = endian::to_le(static_cast<uint64_t>(0xffffffff00000000));
  write(reinterpret_cast<const uint8_t *>(&ka), sizeof(ka));
  if (request) {
    private_.flags |= 0x02;
    startTimer(private_.waitKeepAliveResponseTimeout);
  }
  trace() << "transmit keep alive " + std::string(request ? "request" : "answer") + " (" + peerString() + ')';
}

std::string DataArraySocket::peerString() const { return AbstractSocket::peerAddress() + ':' + std::to_string(AbstractSocket::peerPort()); }

void DataArraySocket::readEvent() {
  if (state_ != AbstractSocket::State::Active) {
    lsError("tried read from inactive socket");
    return;
  }
  for (;;) {
    if (!pendingRead()) break;
    bool start = (private_.readSize == 0);
    if (start) {
      if (pendingRead() < static_cast<int>(sizeof(uint64_t))) return;
      read(reinterpret_cast<uint8_t *>(&private_.readSize), sizeof(uint32_t));
      private_.readSize = endian::from_le(private_.readSize);
      read(reinterpret_cast<uint8_t *>(&private_.readId), sizeof(uint32_t));
      private_.readId = endian::from_le(private_.readId);
      if (private_.readSize == 0) {
        if (private_.readId == 0xffffffff) {
          trace() << "receive keep alive (" + peerString() + ')';
          if (!(private_.flags & 0x02)) sendKeepAlive(false);
          else private_.flags &= ~0x02;
          continue;
        }
        warning_if(private_.readId != 0xffffffff) << LogStream::Color::Red << "read array empty (" + peerString() + ')';
      }
      bool e = false;
      if (private_.readSize > static_cast<uint32_t>(private_.maxReadSize)) {
        setErrorString("Big received size: " + std::to_string(private_.readSize) + "  (" + peerString() + ')');
        e = true;
      } else if (private_.receiveStats->count.load(std::memory_order_relaxed) >= private_.maxReadBuffers) {
        setErrorString("Many receive buffers (" + peerString() + ')');
        e = true;
      } else if (private_.receiveStats->size.load(std::memory_order_relaxed) >= private_.maxReadSize) {
        setErrorString("Receive overflow (" + peerString() + ')');
        e = true;
      }
      if (e) {
        private_.readSize = 0;
        disconnect();
        return;
      }
      private_.receiveByteArray = new DataArray;
    }
    if (private_.readSize > 0) {
      if (!pendingRead()) break;
      DataArray ba = read(private_.readSize - static_cast<uint32_t>(private_.receiveByteArray->size()));
      private_.receiveByteArray->insert(private_.receiveByteArray->end(), ba.begin(), ba.end());
    }
    if (static_cast<uint32_t>(private_.receiveByteArray->size()) == private_.readSize) {
      private_.receiveStats->count.fetch_add(1, std::memory_order_relaxed);
      private_.receiveStats->size.fetch_add(private_.readSize, std::memory_order_relaxed);
      private_.readSize = 0;
      std::shared_ptr<DataArray> ptr(private_.receiveByteArray, [stats = private_.receiveStats](DataArray *da) {
        stats->count.fetch_sub(1, std::memory_order_relaxed);
        stats->size.fetch_sub(da->size(), std::memory_order_relaxed);
        delete da;
      });
      private_.receiveByteArray = nullptr;
      received(ptr, private_.readId);
    }
  }
  if (private_.readTimeout > 0) startTimer(private_.readTimeout);
}

void DataArraySocket::disconnect() {
  if (state_ == AbstractSocket::State::Closing || state_ == AbstractSocket::State::Unconnected) {
    lsWarning("tried disconnect closing or unconnected socket");
    return;
  }
  if (private_.flags & 0x08) return;
  if (!(private_.flags & 0x01)) {
    private_.flags |= 0x08;
    removeTimer();
  } else {
    private_.flags &= ~0x01;
  }
  AbstractTlsSocket::disconnect();
}

std::string DataArraySocket::errorString() const {
  std::string _e;
  auto _f = [this, &_e]() { _e = !private_.errorString.empty() ? private_.errorString : errorString_; };
  Thread *_t = thread_;
  if (_t == Thread::current() || !_t || !_t->invoke(_f, true)) _f();
  return _e;
}

void DataArraySocket::writeEvent() {
  if (pendingWrite() == 0) private_.writeBuffers = 0;
}

void DataArraySocket::setErrorString(const std::string &string) {
  auto _f = [this, string]() { private_.errorString = string; };
  Thread *_t = thread_;
  if (_t == Thread::current() || !_t || !_t->invoke(_f, true)) _f();
}

bool DataArraySocket::transmit(const DataArrayView &ba, uint32_t pi) const {
  Thread *_t = thread_;
  if (!_t) {
    lsError() << "thread is nullptr";
    return false;
  }
  if (state() != AbstractSocket::State::Active) {
    lsWarning("tried transmit to inactive socket");
    return false;
  }
  const std::size_t size = ba.size();
  if (size > static_cast<std::size_t>(private_.maxWriteSize)) {
    auto _f = [this, size]() {
      private_.errorString = "Big transmit size: " + std::to_string(size) + " (" + peerString() + ')';
      const_cast<DataArraySocket *>(this)->disconnect();
    };
    if (_t != Thread::current()) _t->invoke(_f);
    else _f();
    return false;
  }

  uint64_t _v = endian::to_le((static_cast<uint64_t>(pi) << 32) | static_cast<uint32_t>(size));
  DataArray _da(sizeof(_v) + size);
  std::memcpy(_da.data(), &_v, sizeof(_v));
  if (size > 0) std::memcpy(_da.data() + sizeof(_v), ba.data(), size);

  auto fn = [this, _da = std::move(_da), size]() {
    if (state_ != AbstractSocket::State::Active) {
      lsWarning("tried transmit to inactive socket");
      return;
    }
    warning_if(size == 0) << "transmit array empty (" + peerString() + ')';
    const int pending = pendingWrite();
    if (pending == 0) private_.writeBuffers = 0;
    if (private_.writeBuffers >= private_.maxWriteBuffers) {
      private_.errorString = "Many transmit buffers (" + peerString() + ')';
      const_cast<DataArraySocket *>(this)->disconnect();
      return;
    }
    if (pending + size > static_cast<std::size_t>(private_.maxWriteSize)) {
      private_.errorString = "Transmit overflow (" + peerString() + ')';
      const_cast<DataArraySocket *>(this)->disconnect();
      return;
    }

    ++private_.writeBuffers;
    const_cast<DataArraySocket *>(this)->write(_da);
  };

  if (AbstractThread::current() == _t) {
    fn();
    return true;
  }
  return _t->invoke(std::move(fn));
}

void DataArraySocket::setConnectTimeout(int timeout) { private_.waitForConnectTimeout = timeout; }

void DataArraySocket::setReconnectTimeout(int timeout) { private_.reconnectTimeout = timeout; }

void DataArraySocket::setReadTimeout(int timeout) { private_.readTimeout = timeout; }

void DataArraySocket::setWaitForEncryptionTimeout(int timeout) { private_.waitForEncryptionTimeout = timeout; }

void DataArraySocket::setWaitKeepAliveResponseTimeout(int timeout) { ((private_.waitKeepAliveResponseTimeout = timeout) > 0) ? private_.flags |= 0x80 : private_.flags &= ~0x80; }

void DataArraySocket::setReadBuffers(int buffers, int size) {
  private_.maxReadBuffers = buffers;
  private_.maxReadSize = size;
}

void DataArraySocket::setWriteBuffers(int buffers, int size) {
  private_.maxWriteBuffers = buffers;
  private_.maxWriteSize = size;
}

void DataArraySocket::initServerConnection() {
  checkCurrentThread();
  private_.address = peerAddress();
  private_.port = peerPort();
  lsTrace();
  if (!contextEmpty()) {
    private_.sslConnection = 3;
    startTimer(private_.waitForEncryptionTimeout);
    lsDebug() << "server wait for encrypted:" << private_.waitForEncryptionTimeout;
  }
}

void DataArraySocket::setHost(const std::string &address, uint16_t port) const {
  private_.address = address;
  private_.port = port;
}

const std::string DataArraySocket::hostAddress() const { return private_.address; }

uint16_t DataArraySocket::hostPort() const { return private_.port; }

AbstractSocket::State DataArraySocket::state() const { return private_.state.load(std::memory_order_relaxed); }

bool DataArraySocket::connectToHost() {
  checkCurrentThread();
  private_.errorString.clear();
  if (private_.address.empty() || !private_.port) {
    lsWarning("empty host address or port");
    return false;
  }
  if (state_ != AbstractSocket::State::Unconnected) {
    lsWarning("trying connect while not unconnected state");
    return false;
  }
  private_.flags &= 0x84;

  if (!(private_.flags & 0x04)) {
    private_.flags |= 0x04;
    if (private_.waitForConnectTimeout > 0) startTimer(private_.waitForConnectTimeout);
    else { removeTimer(); }
  }

  if (!contextEmpty()) private_.sslConnection = 3;
  return AbstractTlsSocket::connect(private_.address, private_.port);
}

bool DataArraySocket::connect(const std::string &address, uint16_t port) {
  setHost(address, port);
  return connectToHost();
}

namespace AsyncFw {
LogStream &operator<<(LogStream &log, const DataArraySocket &s) { return (log << *static_cast<const AbstractTlsSocket *>(&s)) << '-' << s.private_.readTimeout << s.private_.waitKeepAliveResponseTimeout; }
}  // namespace AsyncFw
