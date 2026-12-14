/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

//! [snippet]
#include <AsyncFw/MainThread>
#include <AsyncFw/AbstractTlsSocket>
#include <AsyncFw/TlsContext>
#include <AsyncFw/AddressResolver>
#include <AsyncFw/File>
#include <AsyncFw/HttpSocket>
#include <AsyncFw/LogStream>

#define SERVER_NAME "github.com"
#define SERVER_PORT 443
#define GET_FILE "/a-ucontrol/AsyncFw"

int main(int, char **) {
  AsyncFw::TlsContext context;

  if (!context.setDefaultVerifyPaths()) {
    logError("Can't set default verify paths");
    return -1;
  }
  context.setVerifyName(SERVER_NAME);

  AsyncFw::Thread _t("HttpSocketThread");
  _t.start();
  AsyncFw::HttpSocket *socket = AsyncFw::HttpSocket::create(&_t);

  socket->setContext(context);

  AsyncFw::AddressResolver addressInfo;
  addressInfo.resolve(SERVER_NAME);
  addressInfo.completed.connect([&socket](int r, const std::vector<std::string> &list) {
    if (r == 0 && !list.empty()) {
      for (const std::string &_s : list) logNotice() << _s;
      socket->connect(list[0], SERVER_PORT);
      return;
    }
    AsyncFw::MainThread::exit(-1);
  });

  socket->stateChanged.connect<AsyncFw::AbstractFunctionConnector::Connection::Direct>([&socket](const AsyncFw::AbstractSocket::State state) {
    if (state == AsyncFw::AbstractSocket::State::Active) {
      logDebug() << "Send request";
      AsyncFw::HttpSocket::Request request(AsyncFw::HttpSocket::Request::Method::Get, GET_FILE);
      request.addHeaderItem("Host: " SERVER_NAME);
      request.send(socket);
    } else if (state == AsyncFw::AbstractSocket::State::Unconnected) {
      AsyncFw::AbstractSocket::Error _error = socket->error();
      if (_error == AsyncFw::AbstractSocket::Error::Closed) logInfo() << "Unconnected";
      else { logError() << socket->errorString(); }
      AsyncFw::MainThread::exit(0);
    }
  });
  socket->received.connect([socket](const AsyncFw::DataArray &answer) {
    AsyncFw::HttpSocket::Response resp(answer);
    logNotice() << static_cast<int>(resp.statusCode()) << resp.mimeType();
    //logNotice() << resp.header();
    logNotice() << resp.content().view(0, 4096);
    socket->disconnect();
  });

  logNotice() << "Start Application";

  logDebug() << *AsyncFw::AbstractThread::current();
  logDebug() << *(AsyncFw::AbstractSocket *)socket;

  int ret = AsyncFw::MainThread::exec();

  logDebug() << *(AsyncFw::AbstractSocket *)socket;

  logNotice() << "End Application" << ret;

  return ret;
}
//! [snippet]
