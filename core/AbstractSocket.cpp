/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <fcntl.h>

#include <algorithm>
#include <cstring>

#include "DataArray.h"
#include "Thread.h"
#include "LogStream.h"

#ifndef _WIN32
  #include <sys/socket.h>
  #include <sys/ioctl.h>
  #include <arpa/inet.h>
  #include <netinet/tcp.h>
  #include <unistd.h>

  #define close_fd ::close
  #define setsockopt_ptr
#else
  #include <winsock2.h>
  #include <ws2tcpip.h>

  #define close_fd ::closesocket
  #define setsockopt_ptr reinterpret_cast<const char *>
  #define SHUT_WR SD_SEND
  #undef errno
  #define errno WSAGetLastError()
  #undef EAGAIN
  #define EAGAIN WSAEWOULDBLOCK
  #undef EINPROGRESS
  #define EINPROGRESS WSAEWOULDBLOCK
#endif

#include "AbstractSocket.h"

#if defined CHECK_EXECUTION_THREAD
  #define checkCurrentThread() \
    if (std::this_thread::get_id() != thread_->id()) lsError() << "executed from different thread"
  #define checkDifferentThread() \
    if (std::this_thread::get_id() == thread_->id()) lsError() << "executed from own thread"
#else
  #define checkCurrentThread()
  #define checkDifferentThread()
#endif

#ifdef EXTEND_SOCKET_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "extend_trace.hpp"

#define SOCKET_CONNECTION_QUEUED 16
//#define SOCKET_REUSEPORT

using namespace AsyncFw;

struct AbstractSocket::Private {
  sockaddr_storage la = {};
  sockaddr_storage pa = {};
  DataArray rda;
  DataArray wda;
  Error error = None;
  std::string errorString;
  int type;
  int protocol;
  int rs = 0;

  // 0x01 — OutputBufferMode::Application (application-level data, requires processing before sending)
  // 0x02 — OutputBufferMode::Network (network bytes ready to send)
  // 0x20 — skip FIONREAD ioctl in AbstractSocket::read_available_fd(): caller knows rs
  // 0x40 — a writeEvent() task is already scheduled
  // 0x80 — there is data in the write buffer wda_, waiting for PollOut event
  uint8_t flags;
};

AbstractSocket::AbstractSocket(OutputBufferMode mode) : AbstractSocket(AF_INET, SOCK_STREAM, IPPROTO_TCP, mode) {}

AbstractSocket::AbstractSocket(int family, int type, int protocol, OutputBufferMode mode) : private_(*new Private) {
  private_.la.ss_family = family;
  private_.pa.ss_family = family;
#ifdef SOCK_CLOEXEC
  private_.type = type | SOCK_CLOEXEC;
#else
  private_.type = type;
#endif
  private_.protocol = protocol;
  private_.flags = mode;
  thread_ = Thread::current();
  std::vector<AbstractSocket *>::iterator it = std::lower_bound(thread_->sockets_.begin(), thread_->sockets_.end(), this, Thread::Compare());
  thread_->sockets_.insert(it, this);
  trace() << LogStream::Color::Gray << '(' + thread_->name() + ')';
}

AbstractSocket::~AbstractSocket() {
  lsTrace() << thread_ << address() + ':' + std::to_string(port()) + '/' + peerAddress() + ':' + std::to_string(peerPort());
  if (state_ != Destroy) {
    trace() << this << "not destroy state:" << static_cast<int>(state_);
    if (thread_) {
      if (fd_ >= 0) thread_->removePollDescriptor(fd_);
      removeFromThread();
    }
  }
  if (fd_ >= 0) close_fd(fd_);
  delete &private_;
}

bool AbstractSocket::listen(const std::string &address, uint16_t port) {
  int _fd = socket(private_.la.ss_family, private_.type, private_.protocol);
  if (_fd < 0) {
    lsError() << "socket descriptor error" << _fd << errno;
    return false;
  }
#ifndef _WIN32
  const int _f = fcntl(_fd, F_GETFL, 0);
  fcntl(_fd, F_SETFL, _f | O_NONBLOCK);
#else
  u_long _nb = 1;
  ioctlsocket(_fd, FIONBIO, &_nb);
#endif
  int _val = 1;
  if (setsockopt(_fd, SOL_SOCKET, SO_REUSEADDR, setsockopt_ptr(&_val), sizeof _val) < 0) lsError("set SO_REUSEADDR");
#if defined(SOCKET_REUSEPORT) && !defined(_WIN32)
  if (setsockopt(_fd, SOL_SOCKET, SO_REUSEPORT, &_val, sizeof _val) < 0) lsError("set SO_REUSEPORT");
#endif

  socklen_t _sa_len;
  if (private_.la.ss_family == AF_INET) {
    sockaddr_in *_sa = reinterpret_cast<sockaddr_in *>(&private_.la);
    _sa->sin_port = htons(port);
    if (inet_pton(AF_INET, address.c_str(), &_sa->sin_addr) != 1) {
      lsError() << "invalid ipv4 address" << address;
      close_fd(_fd);
      return false;
    }
    _sa_len = sizeof(sockaddr_in);
  } else if (private_.la.ss_family == AF_INET6) {
    sockaddr_in6 *_sa = reinterpret_cast<sockaddr_in6 *>(&private_.la);
    _sa->sin6_port = htons(port);
    if (inet_pton(AF_INET6, address.c_str(), &_sa->sin6_addr) != 1) {
      lsError() << "invalid ipv6 address" << address;
      close_fd(_fd);
      return false;
    }
    _sa_len = sizeof(sockaddr_in6);
  } else {
    lsError() << "unsupported address family" << private_.la.ss_family;
    close_fd(_fd);
    return false;
  }

  if (::bind(_fd, reinterpret_cast<struct sockaddr *>(&private_.la), _sa_len) || ::listen(_fd, SOCKET_CONNECTION_QUEUED)) {
    close_fd(_fd);
    lsError() << "listen error:" << port;
    return false;
  }

  socklen_t _l = _sa_len;
  if (::getsockname(_fd, reinterpret_cast<struct sockaddr *>(&private_.la), &_l) < 0) {
    close_fd(_fd);
    lsError() << "getsockname after bind failed:" << errno;
    return false;
  }

  private_.error = None;
  private_.errorString.clear();
  state_ = State::Listening;
  changeDescriptor(_fd);
  thread_->appendPollTask(_fd, AbstractThread::PollIn, [this](AbstractThread::PollEvents _e) { pollEvent(_e); });
  stateEvent();
  return true;
}

void AbstractSocket::activateEvent() {
  if (state_ != State::Connected) {
    lsError() << LogStream::Color::Red << "not connected state";
    return;
  }
  state_ = State::Active;
  stateEvent();
}

void AbstractSocket::changeDescriptor(int _fd) {
  checkCurrentThread();
  std::vector<AbstractSocket *>::iterator it = std::lower_bound(thread_->sockets_.begin(), thread_->sockets_.end(), this, Thread::Compare());
  if (it != thread_->sockets_.end() && *it == this) {
    thread_->sockets_.erase(it);
    fd_ = _fd;
    it = std::lower_bound(thread_->sockets_.begin(), thread_->sockets_.end(), this, Thread::Compare());
    thread_->sockets_.insert(it, this);
  } else lsError() << "descriptor not found" << _fd;
}

int AbstractSocket::read_available_fd() const {
  if (private_.flags & 0x20) return private_.rs;
#ifdef _WIN32
  u_long r;
  if (ioctlsocket(fd_, FIONREAD, &r) < 0) {
    lsError() << fd_ << errno;
    return -2;
  }
#else
  int r;
  if (ioctl(fd_, FIONREAD, &r) < 0) {
    lsError() << fd_ << errno;
    return -2;
  }
#endif
  return r > 0 ? r : -1;
}

void AbstractSocket::setDescriptor(int fd) {
  checkCurrentThread();
#ifndef _WIN32
  const int _f = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, _f | O_NONBLOCK);
#else
  u_long _nb = 1;
  ioctlsocket(fd, FIONBIO, &_nb);
  int _val = 0;
  if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, setsockopt_ptr(&_val), sizeof(_val)) < 0) lsError("set SO_SNDBUF");
#endif
  socklen_t _l;
  /*
  int _val = 1;
  if (setsockopt(_fd, SOL_TCP, TCP_NODELAY, &_val, sizeof _val) < 0) lsError("set TCP_NODELAY");
  _val = 8192;  //!!! need test
  if (setsockopt(_fd, SOL_SOCKET, SO_SNDBUF, &_val, sizeof _val) < 0) lsError("set SO_SNDBUF");
  _val = 16384;
  if (setsockopt(_fd, SOL_SOCKET, SO_RCVBUF, &_val, sizeof _val) < 0) lsError("set SO_RCVBUF");
  _l = sizeof _val;
  if (getsockopt(_fd, SOL_SOCKET, SO_SNDBUF, &_val, &_l) < 0) lsError("SO_SNDBUF");
  else { lsDebug() << "SO_SNDBUF" << LogStream::Color::Red << _val; }
  if (getsockopt(_fd, SOL_SOCKET, SO_RCVBUF, &_val, &_l) < 0) lsError("SO_RCVBUF");
  else { lsDebug() << "SO_RCVBUF" << LogStream::Color::Red << _val; }
*/
  _l = sizeof(private_.la);
  if (getsockname(fd, reinterpret_cast<struct sockaddr *>(&private_.la), &_l) < 0) lsError() << "error socket address";
  _l = sizeof(private_.pa);
  if (getpeername(fd, reinterpret_cast<struct sockaddr *>(&private_.pa), &_l) < 0) lsError() << "error peer address";

  lsTrace() << fd << LogStream::Color::DarkGreen << "local:" << address() + ':' + std::to_string(port()) << "peer:" << peerAddress() + ':' + std::to_string(peerPort());

  changeDescriptor(fd);
  state_ = State::Connected;
  thread_->appendPollTask(fd_, AbstractThread::PollIn, [this](AbstractThread::PollEvents _e) { pollEvent(_e); });
  stateEvent();
}

bool AbstractSocket::connect(const std::string &address, uint16_t port) {
  int _fd = socket(private_.pa.ss_family, private_.type, private_.protocol);
  if (_fd < 0) {
    lsError() << "socket descriptor error";
    return false;
  }
#ifndef _WIN32
  const int _f = fcntl(_fd, F_GETFL, 0);
  fcntl(_fd, F_SETFL, _f | O_NONBLOCK);
#else
  u_long _nb = 1;
  ioctlsocket(_fd, FIONBIO, &_nb);
  int _val = 0;
  if (setsockopt(_fd, SOL_SOCKET, SO_SNDBUF, setsockopt_ptr(&_val), sizeof(_val)) < 0) lsError("set SO_SNDBUF");
#endif
  /*
  int _val = 1;
  if (setsockopt(_fd, SOL_TCP, TCP_NODELAY, &_val, sizeof _val) < 0) lsError("set TCP_NODELAY");
  _val = 8192;  //!!! need test
  if (setsockopt(_fd, SOL_SOCKET, SO_SNDBUF, &_val, sizeof _val) < 0) lsError("set SO_SNDBUF");
  _val = 16384;
  if (setsockopt(_fd, SOL_SOCKET, SO_RCVBUF, &_val, sizeof _val) < 0) lsError("set SO_RCVBUF");
  _l = sizeof _val;
  if (getsockopt(_fd, SOL_SOCKET, SO_SNDBUF, &_val, &_l) < 0) lsError("SO_SNDBUF");
  else { lsDebug() << "SO_SNDBUF" << LogStream::Color::Red << _val; }
  if (getsockopt(_fd, SOL_SOCKET, SO_RCVBUF, &_val, &_l) < 0) lsError("SO_RCVBUF");
  else { lsDebug() << "SO_RCVBUF" << LogStream::Color::Red << _val; }
*/
  socklen_t _sa_len;
  if (private_.pa.ss_family == AF_INET) {
    sockaddr_in *_sa = reinterpret_cast<sockaddr_in *>(&private_.pa);
    _sa->sin_port = htons(port);
    if (inet_pton(AF_INET, address.c_str(), &_sa->sin_addr) != 1) {
      lsError() << "invalid ipv4 address" << address;
      close_fd(_fd);
      return false;
    }
    _sa_len = sizeof(sockaddr_in);
  } else if (private_.pa.ss_family == AF_INET6) {
    sockaddr_in6 *_sa = reinterpret_cast<sockaddr_in6 *>(&private_.pa);
    _sa->sin6_port = htons(port);
    if (inet_pton(AF_INET6, address.c_str(), &_sa->sin6_addr) != 1) {
      lsError() << "invalid ipv6 address" << address;
      close_fd(_fd);
      return false;
    }
    _sa_len = sizeof(sockaddr_in6);
  } else {
    lsError() << "unsupported address family" << private_.pa.ss_family;
    close_fd(_fd);
    return false;
  }

  if (::connect(_fd, reinterpret_cast<struct sockaddr *>(&private_.pa), _sa_len) < 0) {
    if (errno != EINPROGRESS) {
      lsError() << "connect error" << address + ':' + std::to_string(port) << _fd << errno;
      close_fd(_fd);
      return false;
    }
  }

  _sa_len = sizeof(private_.la);
  if (getsockname(_fd, reinterpret_cast<struct sockaddr *>(&private_.la), &_sa_len) < 0) lsError() << "error socket address";

  lsTrace() << _fd << LogStream::Color::DarkGreen << "local:" << this->address() + ':' + std::to_string(this->port()) << "peer:" << peerAddress() + ':' + std::to_string(peerPort());

  private_.error = None;
  private_.errorString.clear();
  state_ = State::Connecting;
  changeDescriptor(_fd);
  thread_->appendPollTask(_fd, AbstractThread::PollOut, [this](AbstractThread::PollEvents _e) { pollEvent(_e); });
  stateEvent();
  return true;
}

void AbstractSocket::disconnect() {
  if (state_ == State::Unconnected) {
    lsError("not connected");
    return;
  }
  if (state_ == State::Closing) {
    lsError("already closing");
    return;
  }
  if (state_ != State::Active) {
    lsWarning("not active");
    close();
    return;
  }
  state_ = State::Closing;
  stateEvent();
  trace() << LogStream::Color::Red << fd_;
  if (private_.wda.empty()) shutdown(fd_, SHUT_WR);
}

DataArray &AbstractSocket::peek() {
  if (private_.rs > 0) read_fd(private_.rda);
  return private_.rda;
}

void AbstractSocket::read_fd(DataArray &da) {
  do {
    da.resize(da.size() + private_.rs);
    int r = read_fd(da.data() + da.size() - private_.rs, private_.rs);
    if (r != private_.rs) {
      private_.errorString = "Read error";
      private_.error = Read;
      lsDebug() << LogStream::Color::Red << private_.errorString << r << private_.rs << errno;
      close();
      return;
    }
    private_.rs = 0;
    private_.flags |= 0x20;
    private_.rs = read_available_fd();
    private_.flags &= ~0x20;
  } while (private_.rs > 0);
  if (private_.rs < 0) private_.rs = 0;
}

int AbstractSocket::read(uint8_t *data, int size) {
  warning_if(size <= 0) << LogStream::Color::Red << "size for read is null";
  int _s;
  if (!private_.rda.empty()) {
    _s = private_.rda.size();
    bool b = size <= static_cast<int>(private_.rda.size());
    memcpy(data, private_.rda.data(), (b) ? size : private_.rda.size());
    if (b) {
      private_.rda.erase(private_.rda.begin(), private_.rda.begin() + size);
      return size;
    }
  } else _s = 0;
  do {
    int r = read_fd(data + _s, size - _s);
    if (r <= 0) break;
    _s += r;
    private_.rs -= r;
    private_.flags |= 0x20;
    private_.rs = read_available_fd();
    private_.flags &= ~0x20;
  } while (_s < size);
  private_.rda.clear();
  return _s;
}

DataArray AbstractSocket::read(int size) {
  warning_if(size <= 0) << LogStream::Color::Red << "size for read is null";
  DataArray _da;
  if (size == std::numeric_limits<int>::max()) {
    if (!private_.rda.empty()) {
      _da += private_.rda;
      private_.rda.clear();
    }
    if (private_.rs > 0) read_fd(_da);
    return _da;
  }
  int _n = private_.rs + private_.rda.size();
  _da.resize(_n < size ? _n : size);
  if (read(_da.data(), _da.size()) != static_cast<int>(_da.size())) return {};
  return _da;
}

int AbstractSocket::write(const uint8_t *data, int size) {
  warning_if(size <= 0 || state_ != Active) << LogStream::Color::Red << "size <= 0 || state_ != Active" << size << (int)state_;
  if ((private_.flags & 0x01) && !private_.wda.empty()) {
    trace() << LogStream::Color::DarkCyan << "private_.wda.insert" << size << private_.wda.size();
    private_.wda.insert(private_.wda.end(), data, data + size);
    return size;
  }
  int _r = write_fd(data, size);
  if (_r == size) {
    if (!(private_.flags & 0x40)) {
      private_.flags |= 0x40;
      AbstractThread::AbstractTask *_t = new Invocable<void()>::Function([this] {
        trace() << LogStream::Color::DarkGreen << "write event task" << private_.flags << (int)state_;
        private_.flags &= ~0x40;
        if (!(private_.flags & 0x80) && state_ == Active) writeEvent();
      });
      if (!thread_->invokeTask(_t)) {
        lsError() << "thread not running";
        private_.flags &= ~0x40;
        delete _t;
      }
    }
  } else if (private_.flags & 0x01) {
    if (!(private_.flags & 0x80)) {
      thread_->modifyPollDescriptor(fd_, AbstractThread::PollIn | AbstractThread::PollOut);
      private_.flags |= 0x80;
      trace() << LogStream::Color::Cyan << "(AbstractThread::PollIn | AbstractThread::PollOut)";
    }
    trace() << LogStream::Color::Cyan << "private_.wda.insert" << size;
    private_.wda.insert(private_.wda.end(), data + ((_r > 0) ? _r : 0), data + size);
    _r = size;
  }
  return _r;
}

int AbstractSocket::write(const DataArray &da) { return write(da.data(), da.size()); }

void AbstractSocket::close() {
  if (fd_ == -1) return;
  thread_->removePollDescriptor(fd_);
  lsTrace() << LogStream::Color::Red << fd_;
  int _fd = fd_;
  changeDescriptor(-1);
  close_fd(_fd);
  state_ = State::Unconnected;
  private_.rs = 0;
  private_.rda.clear();
  private_.wda.clear();
  private_.flags &= ~0x80;
  stateEvent();
}

void AbstractSocket::setError(Error code) { private_.error = code; }

AbstractSocket::Error AbstractSocket::error() const { return private_.error; }

void AbstractSocket::setErrorString(const std::string &string) const {
  lsDebug() << LogStream::Color::DarkRed << string;
  private_.errorString = string;
}

std::string AbstractSocket::errorString() const { return private_.errorString; }

int AbstractSocket::pendingRead() const {
  checkCurrentThread();
  if (private_.rs >= 0) return private_.rs + private_.rda.size();
  int r = read_available_fd();
  if (r < 0) r = 0;
  return (private_.rs = r) + private_.rda.size();
}

int AbstractSocket::pendingWrite() const {
  checkCurrentThread();
  return private_.wda.size();
}

std::string AbstractSocket::address() const {
  if (private_.la.ss_family == AF_INET) {
    char _ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in *>(&private_.la)->sin_addr, _ip, sizeof _ip);
    return _ip;
  }
  char _ip[INET6_ADDRSTRLEN];
  inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6 *>(&private_.la)->sin6_addr, _ip, sizeof _ip);
  return _ip;
}

uint16_t AbstractSocket::port() const {
  if (private_.la.ss_family == AF_INET) return ntohs(((struct sockaddr_in *)&private_.la)->sin_port);
  return ntohs(((struct sockaddr_in6 *)&private_.la)->sin6_port);
}

std::string AbstractSocket::peerAddress() const {
  if (private_.pa.ss_family == AF_INET) {
    char _ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in *>(&private_.pa)->sin_addr, _ip, sizeof _ip);
    return _ip;
  }
  char _ip[INET6_ADDRSTRLEN];
  inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6 *>(&private_.pa)->sin6_addr, _ip, sizeof _ip);
  return _ip;
}

uint16_t AbstractSocket::peerPort() const {
  if (private_.pa.ss_family == AF_INET) return ntohs(((struct sockaddr_in *)&private_.pa)->sin_port);
  return ntohs(((struct sockaddr_in6 *)&private_.pa)->sin6_port);
}

int AbstractSocket::read_fd(void *data, int size) const {
#ifndef _WIN32
  return ::read(fd_, data, size);
#else
  return ::recv(fd_, static_cast<char *>(data), size, 0);
#endif
}

int AbstractSocket::write_fd(const void *data, int size) {
  if ((private_.flags & 0x02) && data != private_.wda.data() && !private_.wda.empty()) {
    trace() << LogStream::Color::DarkCyan << "private_.wda.insert" << size << private_.wda.size();
    private_.wda.insert(private_.wda.end(), static_cast<const char *>(data), static_cast<const char *>(data) + size);
    return size;
  }
#ifndef _WIN32
  int r = ::write(fd_, data, size);
#else
  int r = ::send(fd_, static_cast<const char *>(data), size, 0);
#endif
  if ((private_.flags & 0x02) && data != private_.wda.data()) {
    if (r < size) {
      if (!(private_.flags & 0x80)) {
        thread_->modifyPollDescriptor(fd_, AbstractThread::PollIn | AbstractThread::PollOut);
        private_.flags |= 0x80;
        trace() << LogStream::Color::Cyan << "(AbstractThread::PollIn | AbstractThread::PollOut)";
      }
      trace() << LogStream::Color::Cyan << "private_.wda.insert" << size;
      private_.wda.insert(private_.wda.end(), static_cast<const char *>(data) + ((r > 0) ? r : 0), static_cast<const char *>(data) + size);
    }
    r = size;
  }
  return r;
}

void AbstractSocket::destroy() {
  if (state_ == Destroy) {
    lsDebug() << LogStream::Color::Red << "already destroy state";
    return;
  }
  close();
  state_ = State::Destroy;
  if (!thread_) {
    Thread::current()->invoke([_p = this]() { delete _p; });
    return;
  }
  thread_->invoke([_p = this]() {
    _p->removeFromThread();
    _p->stateEvent();
    delete _p;
  });
  trace();
}

void AbstractSocket::removeFromThread() {
  checkCurrentThread();
  std::vector<AbstractSocket *>::iterator it = std::lower_bound(thread_->sockets_.begin(), thread_->sockets_.end(), this, Thread::Compare());
  if (it != thread_->sockets_.end() && (*it) == this) {
    thread_->sockets_.erase(it);
  } else lsTrace() << LogStream::Color::DarkRed << "not found" << fd_;
  thread_ = nullptr;
}

void AbstractSocket::pollEvent(int _e) {
  trace() << LogStream::Color::DarkMagenta << fd_ << static_cast<int>(_e) << static_cast<int>(state_) << private_.rda.size() << private_.wda.size() << static_cast<int>(private_.flags);
  if (state_ == State::Listening) {
    incomingEvent();
    return;
  }
  if (_e & (AbstractThread::PollHup | AbstractThread::PollErr)) {
    if (state_ == State::Connecting) {
      private_.errorString = "Connection refused";
      private_.error = Refused;
      lsDebug() << LogStream::Color::Red << private_.errorString << "(connecting)" << static_cast<int>(_e);
      close();
      return;
    } else if (state_ == State::Connected) {
      private_.errorString = "Connection closed";
      private_.error = Closed;
      lsDebug() << LogStream::Color::Red << private_.errorString << "(connected)" << static_cast<int>(_e);
      close();
      return;
    }
  }
  if (state_ == State::Connecting) {
    state_ = State::Connected;
    stateEvent();
  }
  if (state_ == State::Connected) {
    if (_e & AbstractThread::PollIn) {
      if (AbstractSocket::read_available_fd() < 0) {
#if defined EPOLL_EDGE_TRIGGERED || defined IO_URING_WAIT
        if (!((int)_e & 0x2000)) return;
#endif
        private_.errorString = "Connection closed";
        private_.error = Closed;
        lsTrace() << LogStream::Color::DarkRed << private_.errorString << "(not active)";
        close();
        return;
      }
    }
    activateEvent();
    if ((state_ != State::Active
#if !defined EPOLL_EDGE_TRIGGERED && !defined IO_URING_WAIT
         || read_available_fd() <= 0
#endif
         ) &&
        !(_e & AbstractThread::PollOut))

      return;
  }
  if (_e & AbstractThread::PollIn) {
    private_.rs = read_available_fd();
    trace_if(private_.rs < 0) << LogStream::Color::Red << "socket empty before read";
    if (private_.rs > 0) {
      readEvent();
      if (private_.rs > 0) {
        lsDebug() << LogStream::Color::Magenta << "read data to rda";
        read_fd(private_.rda);
      }
    } else if (private_.rs < 0) {
      if (private_.rs == -1) {
#if defined EPOLL_EDGE_TRIGGERED || defined IO_URING_WAIT
        if (!((int)_e & 0x2000)) return;
#endif
        private_.errorString = "Connection closed";
        private_.error = Closed;
      } else {
        private_.errorString = "Read error";
        private_.error = Read;
      }
      lsDebug() << LogStream::Color::Red << private_.errorString << "(check available)" << fd_ << private_.rs;
      close();
      return;
    }
    warning_if(fd_ == -1 || AbstractSocket::read_available_fd() > 0) << LogStream::Color::Red << "socket closed or not empty after read" << fd_;
  }
  if (_e & (AbstractThread::PollHup | AbstractThread::PollErr
#if defined EPOLL_EDGE_TRIGGERED || defined IO_URING_WAIT
            | 0x2000
#endif
            )) {
    private_.errorString = "Connection closed";
    private_.error = Closed;
    lsDebug() << LogStream::Color::Red << private_.errorString << "(hup/error)" << static_cast<int>(_e);
    close();
    return;
  }
  if (_e & AbstractThread::PollOut) {
    writeEvent();
    if (private_.wda.empty()) {
    WDA_EMPTY:
      if (fd_ == -1) {
        lsTrace() << LogStream::Color::DarkRed << "socket closed in writeEvent";
        return;
      }
      thread_->modifyPollDescriptor(fd_, AbstractThread::PollIn);
      private_.flags &= ~0x80;
      trace() << LogStream::Color::Magenta << "(AbstractThread::PollIn)";
      if (state_ == State::Closing) shutdown(fd_, SHUT_WR);
      return;
    }
    int r = (private_.flags & Network) ? AbstractSocket::write_fd(private_.wda.data(), private_.wda.size()) : write_fd(private_.wda.data(), private_.wda.size());
    if (r > 0) {
      if (r < static_cast<int>(private_.wda.size())) {
        private_.wda.erase(private_.wda.begin(), private_.wda.begin() + r);
        return;
      }
      private_.wda.clear();
      writeEvent();
      if (private_.wda.empty()) goto WDA_EMPTY;
      return;
    }
    if (r < 0) {
      if (errno == EAGAIN) {
        lsDebug() << LogStream::Color::Red << "try again" << private_.wda.size();
        return;
      }
      private_.errorString = "Write error";
      private_.error = Write;
      lsWarning() << LogStream::Color::Red << private_.errorString << r;
      close();
    }
  }
}

namespace AsyncFw {
LogStream &operator<<(LogStream &log, const AbstractSocket &s) {
  if (s.thread_) s.thread_->invoke([&log, &s]() { log << '(' + s.thread_->name() + ')' << s.fd_ << static_cast<int>(s.state_) << '-' << s.address() + ':' + std::to_string(s.port()) + '/' + s.peerAddress() + ':' + std::to_string(s.peerPort()); }, true);
  else log << "destroying:" << s.address() + ':' + std::to_string(s.port()) + '/' + s.peerAddress() + ':' + std::to_string(s.peerPort());
  return log;
}
}  // namespace AsyncFw
