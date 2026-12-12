/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

//! [snippet]

/*
Ownership rules for DataArrayTcpServer / DataArrayTcpClient
-----------------------------------------------------------
The pool (server/client) owns its worker threads; each live
 connection gets its own worker. These rules keep the model safe:

 1) A DataArraySocket belongs to its worker thread. Never `delete` it:
    only pool->destroySocket(socket) closes, unregisters and destroys it
    across the right threads.
 2) On the server side, socketStateChanged(Unconnected) triggers the
    framework's own disconnect handling (disconnected() + destroySocket)
    — don't touch a disconnected socket from outside.
 3) On the client side, destroySocket(socket) is safe to call from any
    thread at any time; destroying the last socket reaps the worker.
 4) Observe state through pool-level signals
    (DataArrayAbstractTcp::received, connection state on the owner),
    not by reaching into socket internals from foreign threads.
 5) pool->sockets(visitor) runs the visitor on each worker's thread; the
    socket pointers are valid ONLY inside the visitor call.
 6) Destroying the server/client closes all sockets and stops the
    workers — never keep raw socket pointers across that.
*/

#include <AsyncFw/MainThread>
#include <AsyncFw/DataArrayTcpServer>
#include <AsyncFw/DataArrayTcpClient>
#include <AsyncFw/TlsContext>
#include <AsyncFw/LogStream>

using namespace AsyncFw;

int main(int, char **) {
  TlsContext ca;
  ca.generateKey(2048);
  ca.generateCertificate({{"CN", "DataArrayTcpExample-CA"}});

  TlsContext srvTls;
  srvTls.generateKey(2048);
  DataArray req = srvTls.generateRequest({{"CN", "localhost"}}, "DNS:localhost,IP:127.0.0.1");
  srvTls.setCertificate(ca.signRequest(req));
  srvTls.appendTrusted(ca.certificate());
  srvTls.setVerifyPeer(false);

  TlsContext cliTls;
  cliTls.appendTrusted(ca.certificate());
  cliTls.setVerifyName("localhost");

  AsyncFw::DataArrayTcpServer _server;
  AsyncFw::DataArrayTcpClient _client;
  AsyncFw::DataArraySocket *_socket;

  _server.setEncryptionDisabled("127.0.0.1", false);
  _client.setEncryptionDisabled("127.0.0.1", false);
  _server.setTlsContext(srvTls);
  _client.setTlsContext(cliTls);

  _server.received.connect([](const AsyncFw::DataArraySocket *socket, const AsyncFw::DataArraySocket::Received data, uint32_t id) {
    lsDebug() << "Server received" << *socket << *data << id;
    socket->transmit("Ok", id);
  });
  _client.received.connect([](const AsyncFw::DataArraySocket *socket, const AsyncFw::DataArraySocket::Received data, uint32_t id) {
    lsDebug() << "Client received" << *socket << *data << id;
    if (id == 9) AsyncFw::MainThread::exit();
  });

  _client.connectionStateChanged.connect([](const AsyncFw::DataArraySocket *socket) {
    lsDebug() << *socket;
    if (socket->state() == AsyncFw::AbstractSocket::Active) {
      for (int i = 0; i != 10; ++i) socket->transmit("Client transmit", i);
    }
  });

  _server.listen("0.0.0.0", 18080);
  _socket = _client.createSocket();
  _client.connectToHost(_socket, "127.0.0.1", 18080);

  lsNotice() << "Start Application";
  int ret = AsyncFw::MainThread::exec();
  lsNotice() << "End Application" << ret;

  _client.disconnectFromHost(_socket);

  return ret;
}
//! [snippet]
