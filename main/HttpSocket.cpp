/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <algorithm>
#include <cstring>
#include "core/Thread.h"
#include "core/LogStream.h"
#include "HttpSocket.h"

#ifdef EXTEND_SOCKET_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "core/extend_trace.hpp"

#define SOCKET_WRITE_SIZE (1024 * 16)

namespace {
constexpr std::string_view kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

std::string computeAccept(std::string_view key) {
  std::string combined;
  combined.reserve(key.size() + kWsGuid.size());
  combined.append(key);
  combined.append(kWsGuid);

  unsigned char digest[20];
  EVP_Digest(combined.data(), combined.size(), digest, nullptr, EVP_sha1(), nullptr);

  unsigned char b64[32];
  int len = EVP_EncodeBlock(b64, digest, sizeof(digest));
  return std::string(reinterpret_cast<char *>(b64), len);
}

std::string_view trimView(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) sv.remove_prefix(1);
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) sv.remove_suffix(1);
  return sv;
}

bool iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  }
  return true;
}

bool hasHeaderToken(std::string_view value, std::string_view token) {
  std::size_t pos = 0;
  while (pos < value.size()) {
    std::size_t comma = value.find(',', pos);
    std::string_view part = (comma == std::string_view::npos) ? value.substr(pos) : value.substr(pos, comma - pos);
    if (iequals(trimView(part), token)) return true;
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return false;
}
}  // namespace

using namespace AsyncFw;

struct HttpSocket::Private {
  enum class FrameStatus : uint8_t { Incomplete, Text, Binary, Close, Ping, Pong, Error };
  enum class Opcode : uint8_t { Text = 0x1, Binary = 0x2, Close = 0x8, Ping = 0x9, Pong = 0xA };
  struct ParseResult {
    FrameStatus status = FrameStatus::Incomplete;
    std::size_t consumed = 0;
    AsyncFw::DataArray payload;
  };
  struct ClientHandshake {
    std::string request;
    std::string expectedAccept;
  };

  bool makeClientHandshake(std::string_view path, std::string_view host, const std::vector<std::string> &headers, ClientHandshake *out) {
    if (!out) return false;
    unsigned char nonce[16];
    if (RAND_bytes(nonce, sizeof(nonce)) != 1) return false;

    unsigned char keyB64[28];
    int keyLen = EVP_EncodeBlock(keyB64, nonce, sizeof(nonce));
    std::string_view key(reinterpret_cast<char *>(keyB64), keyLen);

    out->expectedAccept = computeAccept(key);
    out->request.clear();
    out->request += "GET ";
    out->request += path.empty() ? std::string_view("/") : path;
    out->request += " HTTP/1.1\r\nHost: ";
    out->request += host;
    out->request += "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ";
    out->request += key;
    out->request += "\r\nSec-WebSocket-Version: 13\r\n";
    for (const std::string &h : headers) out->request += h + "\r\n";
    out->request += "\r\n";
    return true;
  }

  bool verifyServerHandshake(std::string_view responseHeaders, std::string_view expectedAccept) {
    std::size_t end = responseHeaders.find("\r\n\r\n");
    if (end != std::string_view::npos) responseHeaders = responseHeaders.substr(0, end);

    std::size_t lineEnd = responseHeaders.find("\r\n");
    std::string_view statusLine = (lineEnd == std::string_view::npos) ? responseHeaders : responseHeaders.substr(0, lineEnd);
    if (statusLine.find(" 101 ") == std::string_view::npos && !statusLine.ends_with(" 101")) return false;

    bool hasUpgrade = false;
    bool hasConnection = false;
    std::string_view acceptVal;

    std::size_t pos = (lineEnd == std::string_view::npos) ? responseHeaders.size() : lineEnd + 2;
    while (pos < responseHeaders.size()) {
      std::size_t next = responseHeaders.find("\r\n", pos);
      std::string_view line = (next == std::string_view::npos) ? responseHeaders.substr(pos) : responseHeaders.substr(pos, next - pos);
      std::size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        std::string_view k = trimView(line.substr(0, colon));
        std::string_view v = trimView(line.substr(colon + 1));
        if (iequals(k, "Sec-WebSocket-Accept")) acceptVal = v;
        else if (iequals(k, "Upgrade")) hasUpgrade = iequals(v, "websocket");
        else if (iequals(k, "Connection")) hasConnection = hasHeaderToken(v, "Upgrade");
      }
      if (next == std::string_view::npos) break;
      pos = next + 2;
    }

    return hasUpgrade && hasConnection && acceptVal == expectedAccept;
  }

  bool parseClientHandshake(std::string_view requestHeaders, std::string *answerResponse) {
    if (!answerResponse) return false;
    std::size_t end = requestHeaders.find("\r\n\r\n");
    if (end == std::string_view::npos) return false;
    std::string_view hdr = requestHeaders.substr(0, end);

    std::size_t lineEnd = hdr.find("\r\n");
    if (lineEnd == std::string_view::npos) return false;
    if (!hdr.substr(0, lineEnd).starts_with("GET ")) return false;

    std::string_view key;
    std::string_view protocol;
    std::size_t pos = lineEnd + 2;
    while (pos < hdr.size()) {
      std::size_t next = hdr.find("\r\n", pos);
      std::string_view line = (next == std::string_view::npos) ? hdr.substr(pos) : hdr.substr(pos, next - pos);
      std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        std::string_view k = trimView(line.substr(0, colon));
        std::string_view v = trimView(line.substr(colon + 1));
        if (iequals(k, "Sec-WebSocket-Key")) key = v;
        else if (iequals(k, "Sec-WebSocket-Protocol")) protocol = v;
      }
      if (next == std::string_view::npos) break;
      pos = next + 2;
    }

    if (key.empty()) return false;

    *answerResponse =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " +
        computeAccept(key) + "\r\n";
    if (!protocol.empty()) {
      *answerResponse += "Sec-WebSocket-Protocol: ";
      answerResponse->append(protocol);
      *answerResponse += "\r\n";
    }
    *answerResponse += "\r\n";
    return true;
  }

  static int makeFrame(Opcode opcode, const uint8_t *payload, std::size_t size, AsyncFw::DataArray *out, bool mask) {
    if (!out) return -1;
    uint8_t maskKey[4] {};
    if (mask && RAND_bytes(maskKey, sizeof(maskKey)) != 1) return -1;

    std::size_t hdrSize = 2;
    if (size > 65535) hdrSize += 8;
    else if (size > 125) hdrSize += 2;
    if (mask) hdrSize += 4;

    out->resize(hdrSize + size);
    uint8_t *dst = out->data();
    dst[0] = static_cast<uint8_t>(0x80 | static_cast<uint8_t>(opcode));

    std::size_t pos = 2;
    const uint8_t maskBit = mask ? 0x80 : 0x00;
    if (size <= 125) {
      dst[1] = static_cast<uint8_t>(maskBit | size);
    } else if (size <= 65535) {
      dst[1] = static_cast<uint8_t>(maskBit | 126);
      dst[2] = static_cast<uint8_t>((size >> 8) & 0xFF);
      dst[3] = static_cast<uint8_t>(size & 0xFF);
      pos = 4;
    } else {
      dst[1] = static_cast<uint8_t>(maskBit | 127);
      uint64_t len64 = static_cast<uint64_t>(size);
      for (int i = 0; i < 8; ++i) dst[2 + i] = static_cast<uint8_t>((len64 >> (56 - i * 8)) & 0xFF);
      pos = 10;
    }

    if (mask) {
      std::memcpy(dst + pos, maskKey, 4);
      pos += 4;
      for (std::size_t i = 0; i < size; ++i) dst[pos + i] = payload[i] ^ maskKey[i & 3];
    } else if (size > 0 && payload) {
      std::memcpy(dst + pos, payload, size);
    }

    return static_cast<int>(hdrSize + size);
  }

  ParseResult parseFrame(AsyncFw::DataArrayView input, bool expectMasked, std::size_t maxPayloadSize) {
    if (input.size() < 2) return {};

    const uint8_t b0 = static_cast<uint8_t>(input[0]);
    const uint8_t b1 = static_cast<uint8_t>(input[1]);
    const uint8_t opcode = b0 & 0x0F;
    const bool fin = (b0 & 0x80) != 0;
    const bool masked = (b1 & 0x80) != 0;

    if (masked != expectMasked) return {FrameStatus::Error, 0, {}};

    std::size_t off = 2;
    std::size_t len = b1 & 0x7F;

    if (len == 126) {
      if (input.size() < 4) return {};
      len = (static_cast<std::size_t>(static_cast<uint8_t>(input[2])) << 8) | static_cast<std::size_t>(static_cast<uint8_t>(input[3]));
      off = 4;
    } else if (len == 127) {
      if (input.size() < 10) return {};
      if (static_cast<uint8_t>(input[2]) & 0x80) return {FrameStatus::Error, 0, {}};
      len = 0;
      for (int i = 0; i < 8; ++i) len = (len << 8) | static_cast<std::size_t>(static_cast<uint8_t>(input[2 + i]));
      off = 10;
    }

    if (len > maxPayloadSize) return {FrameStatus::Error, 0, {}};

    const std::size_t maskLen = masked ? 4 : 0;
    if (input.size() - off < maskLen || len > input.size() - off - maskLen) return {};

    FrameStatus status = FrameStatus::Error;
    if (opcode == 0x8) status = FrameStatus::Close;
    else if (opcode == 0x9) status = FrameStatus::Ping;
    else if (opcode == 0xA) status = FrameStatus::Pong;
    else if (fin && opcode == 0x1) status = FrameStatus::Text;
    else if (fin && opcode == 0x2) status = FrameStatus::Binary;
    else return {FrameStatus::Error, 0, {}};

    AsyncFw::DataArray payload;
    payload.resize(len);
    const auto *src = reinterpret_cast<const uint8_t *>(input.data()) + off + maskLen;
    if (masked) {
      const auto *maskKey = reinterpret_cast<const uint8_t *>(input.data()) + off;
      for (std::size_t i = 0; i < len; ++i) payload[i] = src[i] ^ maskKey[i & 3];
    } else if (len > 0) {
      std::memcpy(payload.data(), src, len);
    }

    return {status, off + maskLen + len, std::move(payload)};
  }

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

struct HttpSocket::Response::Private {
  std::string statusMessage;
};

void HttpSocket::HttpData::setContent(const DataArray &da) {
  content_ = da;
  contentLength_ = da.size();
}

void HttpSocket::HttpData::setContent(DataArray &&da) {
  contentLength_ = da.size();
  content_ = std::move(da);
}

std::string HttpSocket::HttpData::headerItemValue(const std::string &name) const {
  for (const std::string &item : header_items_) {
    std::size_t colon = item.find(':');
    if (colon == std::string_view::npos) continue;
    if (iequals(trimView(std::string_view(item).substr(0, colon)), name)) { return std::string(trimView(std::string_view(item).substr(colon + 1))); }
  }
  return {};
}

bool HttpSocket::HttpData::parse(const DataArrayView &data, std::string_view *startLine) {
  std::size_t hdrEnd = data.find("\r\n\r\n");
  if (hdrEnd == std::string_view::npos) return false;

  std::string_view hdr = data.substr(0, hdrEnd);
  std::size_t lineEnd = hdr.find("\r\n");
  if (startLine) *startLine = (lineEnd == std::string_view::npos) ? hdr : hdr.substr(0, lineEnd);

  std::size_t pos = (lineEnd == std::string_view::npos) ? hdr.size() : lineEnd + 2;
  while (pos < hdr.size()) {
    std::size_t next = hdr.find("\r\n", pos);
    std::string_view line = (next == std::string_view::npos) ? hdr.substr(pos) : hdr.substr(pos, next - pos);
    if (!line.empty()) {
      std::size_t colon = line.find(':');
      if (colon == std::string_view::npos || colon == 0) return false;
      header_items_.emplace_back(line);
      std::string_view k = trimView(line.substr(0, colon));
      std::string_view v = trimView(line.substr(colon + 1));
      if (iequals(k, "Content-Type")) mimeType_ = std::string(v);
    }
    if (next == std::string_view::npos) break;
    pos = next + 2;
  }

  std::string_view body = data.substr(hdrEnd + 4);
  if (!body.empty()) setContent({body.begin(), body.end()});
  return true;
}

HttpSocket::Request::Request(Method method, const std::string &path) : private_(*new Private()) {
  method_ = method;
  private_.path = path.empty() ? "/" : path;
}

HttpSocket::Request::Request(const DataArrayView &data) : private_(*new Private()) {
  std::string_view startLine;
  if (!parse(data, &startLine)) {
    fail_ = true;
    lsWarning() << "request parse failed";
    return;
  }

  std::size_t sp1 = startLine.find(' ');
  std::size_t sp2 = (sp1 != std::string_view::npos) ? startLine.find(' ', sp1 + 1) : std::string_view::npos;
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
    fail_ = true;
    lsWarning() << "invalid request line:" << startLine;
    return;
  }

  std::string_view methodStr = startLine.substr(0, sp1);
  std::string_view uriStr = startLine.substr(sp1 + 1, sp2 - sp1 - 1);
  std::string_view verStr = startLine.substr(sp2 + 1);
  if (uriStr.empty() || !verStr.starts_with("HTTP/") || verStr.size() <= 5) {
    fail_ = true;
    lsWarning() << "invalid request:" << startLine;
    return;
  }

  private_.path = std::string(uriStr);
  version_ = std::string(verStr.substr(5));

  if (methodStr == "GET") method_ = Method::Get;
  else if (methodStr == "PUT") method_ = Method::Put;
  else if (methodStr == "DELETE") method_ = Method::Delete;
  else if (methodStr == "POST") method_ = Method::Post;
  else if (methodStr == "HEAD") method_ = Method::Head;
  else if (methodStr == "OPTIONS") method_ = Method::Options;
  else if (methodStr == "PATCH") method_ = Method::Patch;
  else if (methodStr == "CONNECT") method_ = Method::Connect;
  else if (methodStr == "TRACE") method_ = Method::Trace;
  else method_ = Method::Unknown;
}

HttpSocket::Request::~Request() { delete &private_; }

std::string HttpSocket::Request::methodName() const {
  switch (method_) {
    case Method::Get: return "GET";
    case Method::Put: return "PUT";
    case Method::Delete: return "DELETE";
    case Method::Post: return "POST";
    case Method::Head: return "HEAD";
    case Method::Options: return "OPTIONS";
    case Method::Patch: return "PATCH";
    case Method::Connect: return "CONNECT";
    case Method::Trace: return "TRACE";
    default: lsTrace() << LogStream::Color::Red << "unknown method" << static_cast<int>(method_);
  }
  return {};
}

const std::string &HttpSocket::Request::uri() const { return private_.path; }

void HttpSocket::Request::send(HttpSocket *socket) {
  DataArray _da = methodName();
  if (_da.empty()) {
    lsError() << "unknown method" << static_cast<int>(method_);
    return;
  }
  _da += ' ' + private_.path + " HTTP/" + version_ + "\r\n";
  for (auto &item : header_items_) { _da += item + "\r\n"; }
  if (!mimeType_.empty()) _da += "Content-Type: " + mimeType_ + "\r\n";
  if (!content().empty()) {
    _da += "Content-Length: " + std::to_string(content_.size()) + "\r\n\r\n";
    _da += content_;
  } else _da += "\r\n";
  socket->write(_da);
}

HttpSocket::Response::Response() : private_(*new Private) {}

HttpSocket::Response::Response(const DataArrayView &data) : private_(*new Private()) {
  std::string_view startLine;
  if (!parse(data, &startLine) || !startLine.starts_with("HTTP/")) {
    statusCode_ = StatusCode::Unknown;
    fail_ = true;
    lsWarning() << "HTTP response parse failed";
    return;
  }

  std::size_t sp1 = startLine.find(' ', 5);
  if (sp1 == std::string_view::npos) {
    statusCode_ = StatusCode::Unknown;
    fail_ = true;
    return;
  }
  version_ = std::string(startLine.substr(5, sp1 - 5));

  std::string_view rest = trimView(startLine.substr(sp1 + 1));
  std::size_t sp2 = rest.find(' ');
  std::string_view codeStr = (sp2 == std::string_view::npos) ? rest : rest.substr(0, sp2);

  int code = 0;
  for (char c : codeStr) {
    if (c < '0' || c > '9') {
      code = 0;
      break;
    }
    code = code * 10 + (c - '0');
  }
  if (code < 100 || code > 599) {
    statusCode_ = StatusCode::Unknown;
    fail_ = true;
    lsWarning() << "Invalid HTTP status code:" << codeStr;
    return;
  }
  statusCode_ = static_cast<StatusCode>(code);
  if (sp2 != std::string_view::npos) private_.statusMessage = std::string(trimView(rest.substr(sp2 + 1)));
}

HttpSocket::Response::~Response() { delete &private_; }

std::string &HttpSocket::Response::statusMessage() const { return private_.statusMessage; }

std::string HttpSocket::Response::reasonPhrase(HttpSocket::Response::StatusCode code) const {
  using StatusCode = HttpSocket::Response::StatusCode;
  switch (code) {
    case StatusCode::Continue: return "Continue";
    case StatusCode::SwitchingProtocols: return "Switching Protocols";
    case StatusCode::Processing: return "Processing";
    case StatusCode::Ok: return "OK";
    case StatusCode::Created: return "Created";
    case StatusCode::Accepted: return "Accepted";
    case StatusCode::NonAuthoritativeInformation: return "Non-Authoritative Information";
    case StatusCode::NoContent: return "No Content";
    case StatusCode::ResetContent: return "Reset Content";
    case StatusCode::PartialContent: return "Partial Content";
    case StatusCode::MultiStatus: return "Multi-Status";
    case StatusCode::AlreadyReported: return "Already Reported";
    case StatusCode::IMUsed: return "IM Used";
    case StatusCode::MultipleChoices: return "Multiple Choices";
    case StatusCode::MovedPermanently: return "Moved Permanently";
    case StatusCode::Found: return "Found";
    case StatusCode::SeeOther: return "See Other";
    case StatusCode::NotModified: return "Not Modified";
    case StatusCode::UseProxy: return "Use Proxy";
    case StatusCode::TemporaryRedirect: return "Temporary Redirect";
    case StatusCode::PermanentRedirect: return "Permanent Redirect";
    case StatusCode::BadRequest: return "Bad Request";
    case StatusCode::Unauthorized: return "Unauthorized";
    case StatusCode::PaymentRequired: return "Payment Required";
    case StatusCode::Forbidden: return "Forbidden";
    case StatusCode::NotFound: return "Not Found";
    case StatusCode::MethodNotAllowed: return "Method Not Allowed";
    case StatusCode::NotAcceptable: return "Not Acceptable";
    case StatusCode::ProxyAuthenticationRequired: return "Proxy Authentication Required";
    case StatusCode::RequestTimeout: return "Request Timeout";
    case StatusCode::Conflict: return "Conflict";
    case StatusCode::Gone: return "Gone";
    case StatusCode::LengthRequired: return "Length Required";
    case StatusCode::PreconditionFailed: return "Precondition Failed";
    case StatusCode::PayloadTooLarge: return "Payload Too Large";
    case StatusCode::UriTooLong: return "URI Too Long";
    case StatusCode::UnsupportedMediaType: return "Unsupported Media Type";
    case StatusCode::RequestRangeNotSatisfiable: return "Range Not Satisfiable";
    case StatusCode::ExpectationFailed: return "Expectation Failed";
    case StatusCode::ImATeapot: return "I'm a Teapot";
    case StatusCode::MisdirectedRequest: return "Misdirected Request";
    case StatusCode::UnprocessableEntity: return "Unprocessable Entity";
    case StatusCode::Locked: return "Locked";
    case StatusCode::FailedDependency: return "Failed Dependency";
    case StatusCode::UpgradeRequired: return "Upgrade Required";
    case StatusCode::PreconditionRequired: return "Precondition Required";
    case StatusCode::TooManyRequests: return "Too Many Requests";
    case StatusCode::RequestHeaderFieldsTooLarge: return "Request Header Fields Too Large";
    case StatusCode::LoginTimeOut: return "Login Time-out";
    case StatusCode::UnavailableForLegalReasons: return "Unavailable For Legal Reasons";
    case StatusCode::InternalServerError: return "Internal Server Error";
    case StatusCode::NotImplemented: return "Not Implemented";
    case StatusCode::BadGateway: return "Bad Gateway";
    case StatusCode::ServiceUnavailable: return "Service Unavailable";
    case StatusCode::GatewayTimeout: return "Gateway Timeout";
    case StatusCode::HttpVersionNotSupported: return "HTTP Version Not Supported";
    case StatusCode::VariantAlsoNegotiates: return "Variant Also Negotiates";
    case StatusCode::InsufficientStorage: return "Insufficient Storage";
    case StatusCode::LoopDetected: return "Loop Detected";
    case StatusCode::NotExtended: return "Not Extended";
    case StatusCode::NetworkAuthenticationRequired: return "Network Authentication Required";
    case StatusCode::NetworkConnectTimeoutError: return "Network Connect Timeout Error";
    default: break;
  }
  return {};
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
  if (state_ != State::Active) {
    lsDebug() << "not active state";
    return;
  }
  trace();
  if (private_.full) clearReceived();
READ:
  AsyncFw::DataArray &_da = peek();
  const std::size_t _s = (ws() ? private_.wsBuffer_.size() : private_.received.size()) + _da.size();
  if (_s > private_.maxReadSize) {
    lsWarning() << "read size limit exceeded:" << _s << ">" << private_.maxReadSize;
    setErrorString("Read size limit exceeded");
    disconnect();
    return;
  }

  if (ws()) {
    if (private_.tid != -1) thread_->modifyTimer(private_.tid, private_.idleTimeout);
    if (_da.empty()) return;
    private_.wsBuffer_ += read();
    const bool isServer = (private_.wsMode_ == Private::WsMode::Server);
    while (!private_.wsBuffer_.empty()) {
      auto res = private_.parseFrame(private_.wsBuffer_.view(), isServer, private_.maxReadSize);
      if (res.status == Private::FrameStatus::Incomplete) break;
      if (res.status == Private::FrameStatus::Error || res.status == Private::FrameStatus::Close) {
        disconnect();
        return;
      }
      private_.wsBuffer_.erase(private_.wsBuffer_.begin(), private_.wsBuffer_.begin() + res.consumed);
      if (res.status == Private::FrameStatus::Ping) {
        DataArray pong;
        private_.makeFrame(Private::Opcode::Pong, res.payload.data(), res.payload.size(), &pong, !isServer);
        write(pong);
      } else if (res.status == Private::FrameStatus::Text || res.status == Private::FrameStatus::Binary) {
        webSocketReceived(res.payload, res.status == Private::FrameStatus::Binary);
        if (state_ != Active) return;
      }
    }
    return;
  }

  if (private_.tid != -1) thread_->modifyTimer(private_.tid, private_.idleTimeout);

  if (private_.received.empty()) {
    std::size_t i = _da.view().find("\r\n\r\n");
    if (i == std::string::npos) return;

    private_.headerSize = i;

    private_.received += read(private_.headerSize + 4);  // received_ contains only the header section here

    if (private_.wsMode_ == Private::WsMode::ClientHandshaking) {
      if (!private_.verifyServerHandshake(private_.received.view(), private_.wsExpectedAccept_)) {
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
      if (state_ == Active && pendingRead() > 0) goto READ;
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
      std::string_view tail = _da.view().substr(_s + 2);
      if (tail.starts_with("\r\n")) {
        _da.erase(_da.begin(), _da.begin() + _s + 4);
      } else {
        std::size_t end = tail.find("\r\n\r\n");
        if (end == std::string_view::npos) {
          if (_da.size() > private_.maxReadSize) {
            lsWarning("chunk trailer too long");
            disconnect();
          }
          return;
        }
        _da.erase(_da.begin(), _da.begin() + _s + 2 + end + 4);
      }
      if (!_da.empty()) {
        lsWarning() << "unexpected data after chunked body:" << _da.size() << "bytes (" << peerAddress() << ":" << peerPort() << ")";
        disconnect();
        return;
      }
      private_.full = true;
      received(private_.received);
      return;
    }

    if (_da.size() < _n + _s + 4) return;
    _da.erase(_da.begin(), _da.begin() + _s + 2);
    private_.received += read(_n);
    if (_da[0] != '\r' || _da[1] != '\n') {
      lsWarning("invalid chunk terminator");
      disconnect();
      return;
    }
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
  auto _f = [this, &address, port, &_r]() { _r = AbstractTlsSocket::connect(address, port); };
  if (thread_ != Thread::current()) thread_->invoke(_f, true);
  else _f();
  return _r;
}

void HttpSocket::disconnect() {
  thread_->invoke([this]() { AbstractTlsSocket::disconnect(); });
}

void HttpSocket::close() {
  thread_->invoke([this]() {
    private_.wsBuffer_.clear();
    clearReceived();
    AbstractTlsSocket::close();
  });
}

void HttpSocket::destroy() {
  thread_->invoke([this]() { AbstractTlsSocket::destroy(); });
}

void HttpSocket::clearReceived() {
  private_.received.clear();
  private_.full = false;
  private_.contentLength = std::string::npos;
  trace();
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

int HttpSocket::makeWebSocketFrame(const DataArrayView &data, DataArray *out, bool bin, bool mask) {
  auto op = bin ? Private::Opcode::Binary : Private::Opcode::Text;
  return Private::makeFrame(op, reinterpret_cast<const uint8_t *>(data.data()), data.size(), out, mask);
}

bool HttpSocket::ws() const { return private_.wsMode_ == Private::WsMode::Server || private_.wsMode_ == Private::WsMode::Client; }

bool HttpSocket::webSocketUpgrade(const std::string &path, const std::string &host, const std::vector<std::string> &headers) {
  if (state_ != Active || private_.wsMode_ != Private::WsMode::None) return false;
  Private::ClientHandshake hs;
  if (!private_.makeClientHandshake(path, host, headers, &hs)) return false;
  private_.wsExpectedAccept_ = std::move(hs.expectedAccept);
  private_.wsMode_ = Private::WsMode::ClientHandshaking;
  return write(hs.request) > 0;
}

bool HttpSocket::switchingProtocols(const std::string_view &request) {
  if (private_.wsMode_ != Private::WsMode::None) return false;
  std::string answer;
  if (!private_.parseClientHandshake(request, &answer)) return false;
  private_.wsMode_ = Private::WsMode::Server;
  write(answer);
  return true;
}

bool HttpSocket::webSocketSend(const DataArrayView &data, bool bin) {
  if (!ws() || state_ != Active) return false;
  DataArray _out;
  if (HttpSocket::makeWebSocketFrame(data, &_out, bin, private_.wsMode_ == Private::WsMode::Client) <= 0) return false;
  return write(_out) > 0;
}

namespace AsyncFw {
LogStream &operator<<(LogStream &log, const HttpSocket &s) { return log << static_cast<const AbstractTlsSocket &>(s) << s.private_.full; }
}  // namespace AsyncFw
