#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "../core/DataArray.h"

namespace llm::websocket {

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

bool makeClientHandshake(std::string_view path, std::string_view host, const std::vector<std::string> &headers, ClientHandshake *out);
bool verifyServerHandshake(std::string_view responseHeaders, std::string_view expectedAccept);
bool parseClientHandshake(std::string_view requestHeaders, std::string *answerResponse);

int makeFrame(Opcode opcode, const uint8_t *payload, std::size_t size, AsyncFw::DataArray *out, bool mask = false);
ParseResult parseFrame(AsyncFw::DataArrayView input, bool expectMasked, std::size_t maxPayloadSize);

}  // namespace llm::websocket
