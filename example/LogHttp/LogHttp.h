/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file LogHttp.h @brief The LogHttp class. */

#include <string>

namespace AsyncFw {
class HttpServer;
class Log;

/** @class LogHttp LogHttp.h <AsyncFw/LogHttp> @brief Web-based real-time log viewer over HTTP and WebSocket.
@details Attaches HTTP routes and a WebSocket streaming endpoint to an existing HttpServer to serve an interactive browser UI and push new Log records in real time. */
class LogHttp {
public:
  /** @brief Constructs a LogHttp viewer bound to an existing HttpServer and Log instance.
  @param server Target HttpServer where routes will be registered (if nullptr, uses HttpServer::instance()).
  @param log Target Log database source (if nullptr, uses Log::instance()).
  @param basePath URL prefix for the viewer (e.g. "" or "/logs"). */
  LogHttp(HttpServer *server = nullptr, Log *log = nullptr, const std::string &basePath = {});
  ~LogHttp();

  LogHttp(const LogHttp &) = delete;
  LogHttp &operator=(const LogHttp &) = delete;

private:
  struct Private;
  Private &private_;
};
}  // namespace AsyncFw
