#include <cctype>
#include <cstring>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include "websocket.hpp"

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

namespace llm::websocket {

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

int makeFrame(Opcode opcode, const uint8_t *payload, std::size_t size, AsyncFw::DataArray *out, bool mask) {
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

}  // namespace llm::websocket
