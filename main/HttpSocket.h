/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file HttpSocket.h @brief The HttpSocket class. */

#include "../core/FunctionConnector.h"
#include "../core/DataArray.h"
#include "../core/AbstractTlsSocket.h"
#include "File.h"

namespace AsyncFw {
/** @class HttpSocket HttpSocket.h <AsyncFw/HttpSocket> @brief Asynchronous HTTP/1.1 client and server socket with optional TLS encryption.
@details Extends AbstractTlsSocket to parse HTTP headers, Content-Length payloads, and chunked transfer encoding, as well as stream files with progress tracking. Network operations (connect, disconnect, close, destroy) are safely marshaled to the socket's owning thread.
@par Example
@snippet HttpSocket/main.cpp snippet */
class HttpSocket : public AsyncFw::AbstractTlsSocket {
  friend LogStream &operator<<(LogStream &, const HttpSocket &);

public:
  /** @brief Creates a new HttpSocket instance bound to the specified thread. @param _t Target execution thread. If nullptr, binds to the current thread. @return Pointer to the newly allocated HttpSocket instance. */
  static HttpSocket *create(AsyncFw::Thread *_t = nullptr);
  /** @brief Creates a WebSocket frame from a payload. @param data Source payload to wrap. @param out Destination buffer for the framed output. @param bin If true, creates a BINARY_FRAME, otherwise a TEXT_FRAME. @param mask If true, applies a random 4-byte mask to the payload (required for client-to-server frames per RFC 6455). @return The size of the constructed frame in bytes, or <= 0 on error. */
  static int makeWebSocketFrame(const DataArray &, DataArray *, bool, bool = false);

  /** @brief Handles socket state transitions and manages read timeout lifecycle. */
  void stateEvent() override;
  /** @brief Completes TLS handshake if configured and arms the read timeout timer. */
  void activateEvent() override;
  /** @brief Parses incoming data: WebSocket frames if upgraded, otherwise HTTP headers, Content-Length payloads, and chunked encoding. */
  void readEvent() override;
  /** @brief Drives chunked file streaming or emits writeContent() when the write buffer has space. */
  void writeEvent() override;

  /** @brief Initiates an asynchronous connection to the specified host and port on the socket's thread. @param address Target IPv4/IPv6 address string. @param port Target TCP port number. @return True if the connection sequence was successfully initiated. */
  bool connect(const std::string &, uint16_t) override;
  /** @brief Gracefully shuts down the TLS/TCP connection on the socket's thread. */
  void disconnect() override;
  /** @brief Immediately closes the socket and cancels any active read timeout timer. */
  void close() override;
  /** @brief Schedules deferred asynchronous destruction of the socket on its owning thread. */
  void destroy() override;

  /** @brief Returns a non-owning view of the parsed HTTP header section (excluding the trailing CRLFCRLF). @return DataArrayView pointing to the raw HTTP headers. */
  DataArrayView header();
  /** @brief Returns a non-owning view of the assembled HTTP message body. @return DataArrayView pointing to the payload bytes. */
  DataArrayView content();
  /** @brief Opens a local file and streams its contents asynchronously over the socket.
  @details Emits progress() updates as chunks are written and automatically disconnects if connectionClose is set or a read error occurs.
  @param fn Path to the regular file to transmit. */
  void sendFile(const std::string &);
  /** @brief Sets the inactivity timeout in milliseconds.
  @param timeout Timeout duration in milliseconds (0 disables the timeout, default is 10000 ms). */
  void setIdleTimeout(int);
  /** @brief Sets the maximum allowed size for a single incoming HTTP message (headers + body).
  @param size Maximum message size in bytes (default is 16 MiB). */
  void setMaxReadSize(std::size_t);

  /** @brief Performs the WebSocket upgrade handshake on this socket.
  @details Parses the HTTP Upgrade request, validates it, and sends the 101 Switching Protocols response. After a successful upgrade, the socket transitions to WebSocket frame I/O mode and begins emitting webSocketReceived().
  @param request The raw HTTP request header bytes. @return True if the handshake succeeded and the socket is now in WebSocket mode. */
  bool switchingProtocols(const std::string_view &);
  /** @brief Initiates a WebSocket client upgrade handshake over an active HTTP connection. @param path Request URI path (e.g., "/ws"). @param host Host header value (e.g., "localhost" or "example.com"). @param headers Optional extra HTTP headers (each formatted as "Key: Value", without trailing CRLF). @return True if the handshake request was successfully generated and queued for writing. */
  bool webSocketUpgrade(const std::string &path, const std::string &host, const std::vector<std::string> &headers = {});
  /** @brief Returns true if a WebSocket protocol upgrade has been completed on this socket. */
  bool ws() const;
  /** @brief Formats and sends a WebSocket frame to this socket. @param data The payload to wrap in a WebSocket frame. @param bin If true, sends a binary frame; otherwise sends a text frame (default). @return True if the frame was successfully queued for writing. */
  bool webSocketSend(const DataArray &, bool = false);

  /** @brief Emitted whenever the underlying socket connection state changes. */
  FunctionConnector<const AbstractSocket::State>::Protected<HttpSocket> stateChanged;
  /** @brief Emitted when a complete HTTP message (headers and body) has been received.
  @note The passed DataArray reference remains valid until the next read/write cycle clears the internal receive buffer. */
  FunctionConnector<const DataArray &>::Protected<HttpSocket> received;
  /** @brief Emitted when the socket is ready to accept more outgoing payload data. */
  FunctionConnector<>::Protected<HttpSocket> writeContent;
  /** @brief Emitted during sendFile() to report upload completion percentage (0..100). */
  FunctionConnector<int>::Protected<HttpSocket> progress;
  /** @brief Emitted when the client WebSocket upgrade handshake (HTTP 101) succeeds. */
  FunctionConnector<>::Protected<HttpSocket> webSocketConnected;
  /** @brief Signal connector emitted when incoming validated WebSocket framed blocks are assembled for read operations. */
  AsyncFw::FunctionConnector<const DataArray &, bool>::Protected<HttpSocket> webSocketReceived;

protected:
  HttpSocket();
  ~HttpSocket();
  /** @brief Emits the received() signal with the provided payload. */
  void sendReceived(const DataArray &da) { received(da); }
  /** @brief Resets the internal receive buffer and parser state for the next keep-alive message. */
  void clearReceived();
  bool connectionClose = false;  ///< If true, closes the connection after completing the current file transfer (e.g., HTTP/1.0).

private:
  struct Private;
  Private &private_;
};
}  // namespace AsyncFw
