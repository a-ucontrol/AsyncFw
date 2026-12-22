/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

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
  class HttpData {
  public:
    virtual ~HttpData() = default;

    /** @brief Appends a custom HTTP header line to the message. @param ba The fully formatted header string (e.g., "X-Custom-Header: value"). */
    void addHeaderItem(const std::string &ba) { header_items_.push_back(ba); }
    /** @brief Extracts the value of a specific HTTP header (case-insensitive). @param name The target header key (case-insensitive depending on parser rules). @return The associated header value or an empty string if missing. */
    std::string headerItemValue(const std::string &) const;
    /** @brief Retrieves the current MIME type. */
    std::string mimeType() const { return mimeType_; }
    /** @brief Sets the MIME content type. @param mime The MIME type string (e.g., "text/html", "application/json"). */
    void setMimeType(const std::string &mime) { mimeType_ = mime; }
    /** @brief Retrieves the HTTP protocol version string (e.g., "1.1"). */
    std::string version() const { return version_; }
    /** @brief Retrieves the current payload body. */
    const DataArray &content() const { return content_; }
    /** @brief Sets the payload content from a raw DataArray. */
    void setContent(const AsyncFw::DataArray &);
    void setContent(AsyncFw::DataArray &&);
    /** @brief Evaluates whether the request parser flagged any structural formatting errors. */
    bool fail() const { return fail_; }

  protected:
    bool parse(const DataArrayView &, std::string_view *);

    std::string version_ = "1.1";
    std::string mimeType_;
    DataArray content_;
    uint64_t contentLength_ = 0;
    std::vector<std::string> header_items_;
    bool fail_ = false;
  };

  class Request : public HttpData {
  public:
    /** @brief Enumeration of supported HTTP request methods. */
    enum class Method {
      Unknown = 0x0000,
      Get = 0x0001,
      Put = 0x0002,
      Delete = 0x0004,
      Post = 0x0008,
      Head = 0x0010,
      Options = 0x0020,
      Patch = 0x0040,
      Connect = 0x0080,
      Trace = 0x0100,
      //AnyKnown = Get | Put | Delete | Post | Head | Options | Patch | Connect | Trace,
    };

    Request(Method method = Method::Get, const std::string &path = "/");
    Request(const DataArrayView &);
    virtual ~Request() override;
    /** @brief Returns the HTTP method of the request. */
    Method method() const { return method_; }
    /** @brief Returns the string representation of the HTTP method (e.g., "GET", "POST"). */
    std::string methodName() const;

    std::string uri() const;

    void send(HttpSocket *);

  protected:
    Method method_ = Method::Unknown;

  private:
    struct Private;
    Private &private_;
  };

  class Response : public HttpData {
  public:
    /** @brief Standard HTTP status codes (as per RFC 7231). */
    enum class StatusCode {
      Unknown = 0,
      Continue = 100,
      SwitchingProtocols = 101,
      Processing = 102,
      Ok = 200,
      Created = 201,
      Accepted = 202,
      NonAuthoritativeInformation = 203,
      NoContent = 204,
      ResetContent = 205,
      PartialContent = 206,
      MultiStatus = 207,
      AlreadyReported = 208,
      IMUsed = 226,
      MultipleChoices = 300,
      MovedPermanently = 301,
      Found = 302,
      SeeOther = 303,
      NotModified = 304,
      UseProxy = 305,
      TemporaryRedirect = 307,
      PermanentRedirect = 308,
      BadRequest = 400,
      Unauthorized = 401,
      PaymentRequired = 402,
      Forbidden = 403,
      NotFound = 404,
      MethodNotAllowed = 405,
      NotAcceptable = 406,
      ProxyAuthenticationRequired = 407,
      RequestTimeout = 408,
      Conflict = 409,
      Gone = 410,
      LengthRequired = 411,
      PreconditionFailed = 412,
      PayloadTooLarge = 413,
      UriTooLong = 414,
      UnsupportedMediaType = 415,
      RequestRangeNotSatisfiable = 416,
      ExpectationFailed = 417,
      ImATeapot = 418,
      MisdirectedRequest = 421,
      UnprocessableEntity = 422,
      Locked = 423,
      FailedDependency = 424,
      UpgradeRequired = 426,
      PreconditionRequired = 428,
      TooManyRequests = 429,
      RequestHeaderFieldsTooLarge = 431,
      LoginTimeOut = 440,
      UnavailableForLegalReasons = 451,
      InternalServerError = 500,
      NotImplemented = 501,
      BadGateway = 502,
      ServiceUnavailable = 503,
      GatewayTimeout = 504,
      HttpVersionNotSupported = 505,
      VariantAlsoNegotiates = 506,
      InsufficientStorage = 507,
      LoopDetected = 508,
      NotExtended = 510,
      NetworkAuthenticationRequired = 511,
      NetworkConnectTimeoutError = 599
    };

    Response();
    Response(const DataArrayView &);
    virtual ~Response();
    /** @brief Retrieves the currently assigned HTTP status code. */
    StatusCode statusCode() const { return statusCode_; }
    std::string &statusMessage() const;
    std::string reasonPhrase(StatusCode) const;

  protected:
    StatusCode statusCode_ = Response::StatusCode::Ok;

  private:
    struct Private;
    Private &private_;
  };

  /** @brief Creates a new HttpSocket instance bound to the specified thread. @param _t Target execution thread. If nullptr, binds to the current thread. @return Pointer to the newly allocated HttpSocket instance. */
  static HttpSocket *create(AsyncFw::Thread *_t = nullptr);
  /** @brief Creates a WebSocket frame from a payload. @param data Source payload to wrap. @param out Destination buffer for the framed output. @param bin If true, creates a BINARY_FRAME, otherwise a TEXT_FRAME. @param mask If true, applies a random 4-byte mask to the payload (required for client-to-server frames per RFC 6455). @return The size of the constructed frame in bytes, or <= 0 on error. */
  static int makeWebSocketFrame(const DataArrayView &, DataArray *, bool, bool = false);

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
  //DataArrayView header();
  /** @brief Returns a non-owning view of the assembled HTTP message body. @return DataArrayView pointing to the payload bytes. */
  //DataArrayView content();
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
  bool webSocketSend(const DataArrayView &, bool = false);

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
