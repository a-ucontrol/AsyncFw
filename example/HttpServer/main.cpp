/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

//! [snippet]
#include <AsyncFw/HttpServer>
#include <AsyncFw/MainThread>
#include <AsyncFw/TlsContext>
#include <AsyncFw/LogStream>

using namespace AsyncFw;

int main(int argc, char *argv[]) {
  bool _tst = argc == 2 && std::string(argv[1]) == "--tst";
  HttpServer _http {HTTP_SERVER_HOME};

  _http.setPeek([](const HttpServer::Request &request, std::any) {
    lsTrace() << request.path() << request.headerItemValue("ID");
    if (request.headerItemValue("ID") == "A1") {
      request.response()->setStatusCode(HttpServer::Response::StatusCode::Forbidden);
      request.response()->send();
      return false;
    }
    return true;
  });

  _http.addRoute("/quit", HttpServer::Request::Method::Get, [_tst, &_http](const HttpServer::Request &request) {
    HttpServer::Response *resp = request.response();
    resp->setMimeType("octet-stream");
    resp->setStatusCode(HttpServer::Response::StatusCode::Ok);
    resp->send();
    if (!_tst) {
      _http.close();
      MainThread::exit();
    }
  });

  if (_tst) {
    TlsContext ca;
    ca.generateKey(2048);
    ca.generateCertificate({{"CN", "HttpServerExample-CA"}});

    TlsContext srvTls;
    srvTls.generateKey(2048);
    DataArray req = srvTls.generateRequest({{"CN", "localhost"}}, "DNS:localhost,IP:127.0.0.1");
    srvTls.setCertificate(ca.signRequest(req));
    srvTls.appendTrusted(ca.certificate());
    srvTls.setVerifyPeer(false);

    TlsContext cliTls;
    cliTls.appendTrusted(ca.certificate());
    cliTls.setVerifyName("localhost");

    _http.setTlsContext(srvTls);

    _http.listen(18080);

    HttpSocket *_socket = HttpSocket::create();
    _socket->setContext(cliTls);
    _socket->stateChanged.connect([_socket](const AsyncFw::AbstractSocket::State state) {
      if (state == AsyncFw::AbstractSocket::State::Active) {
        logDebug() << "Send request";
        HttpSocket::Request request(HttpSocket::Request::Method::Get, "/");
        request.addHeaderItem("Host: localhost");
        request.send(_socket);
        return;
      }
      if (state == AsyncFw::AbstractSocket::State::Unconnected) MainThread::exit();
    });
    _socket->received.connect<AbstractFunctionConnector::Connection::Queued>([_socket](const AsyncFw::DataArray &_da) {
      HttpSocket::Response resp(_da);
      lsDebug() << _da.view(0, _da.size() > 1024 ? 1024 : _da.size());
      if (resp.statusCode() == HttpSocket::Response::StatusCode::Forbidden) {
        logDebug() << "Send quit";
        HttpSocket::Request request(HttpSocket::Request::Method::Get, "/quit");
        request.addHeaderItem("Host: localhost");
        request.send(_socket);
        return;
      }
      if (resp.statusCode() == HttpSocket::Response::StatusCode::Ok && resp.headerItemValue("Content-Length") == "0") {
        _socket->disconnect();
        return;
      }
      lsDebug() << "Send quit A1";
      HttpSocket::Request request(HttpSocket::Request::Method::Get, "/quit");
      request.addHeaderItem("Host: localhost");
      request.addHeaderItem("ID: A1");
      request.send(_socket);
    });
    _socket->connect("127.0.0.1", 18080);
  } else _http.listen(18080);

  lsNotice() << "Start Application";
  int ret = MainThread::exec();
  lsNotice() << "End Application" << ret;

  return ret;
}
//! [snippet]
