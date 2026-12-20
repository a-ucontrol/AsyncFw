/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

//! [snippet]
#include <AsyncFw/MainThread>
#include <AsyncFw/HttpServer>
#include <AsyncFw/Log>
#include <AsyncFw/Timer>
#include <AsyncFw/Version>

#include "LogHttp.h"

using namespace AsyncFw;

int main(int argc, char *argv[]) {
  bool tst = argc == 2 && std::string_view(argv[1]) == "--tst";

  Thread logThread {"LogThread"};
  logThread.start();
  logThread.invoke([]() {
    Log *log = Instance<Log>::create(1000);
    log->setLevel(LogStream::Trace);
    log->setConsoleLevel(LogStream::Info);
  }, true);

  HttpServer http;
  LogHttp logHttp(&http);

  if (!http.listen(18080)) {
    logError() << "Failed to listen on port 18080";
    return -1;
  }

  logNotice() << "Version:" << Version::str() << "Git:" << Version::git();

  Timer demoTimer;
  HttpSocket *tstClient = nullptr;
  Timer::SingleGuard tstTimeout;
  FunctionConnectionGuard _g;

  if (tst) {
    tstClient = HttpSocket::create();
    tstClient->stateChanged.connect<AbstractFunctionConnector::Connection::Direct>([tstClient](AbstractSocket::State state) {
      if (state == AbstractSocket::State::Active) {
        tstClient->webSocketUpgrade("/ws", "localhost");
      } else if (state == AbstractSocket::State::Unconnected) {
        tstClient->destroy();
      }
    });
    _g = tstClient->webSocketReceived.connect<AbstractFunctionConnector::Connection::Direct>([tstClient, &http, &_g](const DataArray &data, bool) {
      _g = {};
      std::string_view payload = data.view();
      logInfo() << "Test client received:" << payload;
      tstClient->disconnect();
      http.close();
      MainThread::exit(payload.find("Version:") != std::string_view::npos ? 0 : -1);
    });
    tstTimeout = Timer::single(1000, []() {
      logError() << "timeout";
      MainThread::exit(-1);
    });
    tstClient->connect("127.0.0.1", 18080);
  } else {
    int counter = 0;
    demoTimer.timeout.connect([&counter]() {
      ++counter;
      logTrace() << "Heartbeat tick" << counter;
      lsDebug() << LogStream::Color::Cyan << "Inline cyan" << LogStream::Color::Default << "debug payload step" << counter;
      logInfo() << "Processed request #" << counter;
      if (counter % 3 == 0) lsWarning() << LogStream::Color::Yellow << "High latency detected on step" << counter;
      if (counter % 5 == 0) logError() << "Simulated transient error #" << counter;
    });
    demoTimer.start(1000);
    logNotice() << "Open in browser: http://127.0.0.1:18080";
  }

  return MainThread::exec();
}
//! [snippet]
