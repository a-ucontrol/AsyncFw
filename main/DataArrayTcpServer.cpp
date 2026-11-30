/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <algorithm>
#include "core/LogStream.h"
#include "ListenSocket.h"
#include "DataArraySocket.h"
#include "DataArrayTcpServer.h"

using namespace AsyncFw;

DataArrayTcpServer::DataArrayTcpServer(const std::string &name) : DataArrayAbstractTcp(name) {
  listener = std::make_unique<ListenSocket>();
  listener->incoming.connect([this](int descriptor, const std::string &address, bool *accept) { *accept = incomingConnection(descriptor, address); });
  alwaysConnect_.emplace_back("127.0.0.1");
  lsTrace();
}

DataArrayTcpServer::~DataArrayTcpServer() {
  // Must run here (before member destruction) to drain any pending tasks on the owner thread, e.g. disconnected().
  DataArrayTcpServer::quit();
  lsTrace();
}

void DataArrayTcpServer::quit() {
  close();
  sockets([](const DataArraySocket *socket) { const_cast<DataArraySocket *>(socket)->close(); });
  DataArrayAbstractTcp::quit();
}

bool DataArrayTcpServer::listen(const std::string &address, uint16_t port) { return listener->listen(address, port); }

void DataArrayTcpServer::close() { listener->close(); }

void DataArrayTcpServer::setAlwaysConnect(const std::vector<std::string> &list) { alwaysConnect_ = list; }

bool DataArrayTcpServer::listening() { return listener->port() != 0; }

bool DataArrayTcpServer::incomingConnection(int socketDescriptor, const std::string &address) {
  lsTrace("readTimeout: {}, waitKeepAliveAnswerTimeout: {}, waitForEncryptionTimeout: {}, maxThreads: {}, maxSockets: {}, maxReadBuffers = {}, maxReadSize = {}, maxWriteBuffers = {}, maxWriteSize = {}", readTimeout, waitKeepAliveAnswerTimeout, waitForEncryptionTimeout, maxThreads, maxSockets, maxReadBuffers, maxReadSize, maxWriteBuffers, maxWriteSize);
  Thread *serverThread = nullptr;
  bool _start = false;
  {  //lock scope
    Thread::LockGuard lock(mutex);
    if (threads_.size() < maxThreads) {
      serverThread = new Thread(name() + " thread", this);
      _start = true;
    } else {
      serverThread = static_cast<Thread *>(findMinimalSocketsThread());
      if (!serverThread && std::find(alwaysConnect_.begin(), alwaysConnect_.end(), address) != alwaysConnect_.end()) serverThread = static_cast<Thread *>(threads_.at(0));
      if (!serverThread) {
        lsError() << "many connections";
        return false;
      }
    }
    ++serverThread->sockets_count_;
  }
  if (_start) serverThread->start();
  bool encrypt = std::find(disabledEncryptionHosts_.begin(), disabledEncryptionHosts_.end(), address) == disabledEncryptionHosts_.end() && !tlsContext.empty();
  serverThread->invoke([serverThread, socketDescriptor, encrypt]() { serverThread->createSocket(socketDescriptor, encrypt); }, true);
  return true;
}

void DataArrayTcpServer::Thread::createSocket(int socketDescriptor, bool encrypt) {
  DataArraySocket *tcpSocket = new DataArraySocket();
  initSocket(tcpSocket);

  DataArrayTcpServer *_server = server();
  tcpSocket->stateChanged.connect([_server, tcpSocket](AbstractSocket::State state) {
    if (state != AbstractSocket::State::Unconnected) return;
    _server->thread_->invoke([_server, tcpSocket]() { _server->disconnected(tcpSocket); });
    Thread *thread = static_cast<Thread *>(tcpSocket->thread());
    thread->destroySocket(tcpSocket);
    {  //lock scope
      Thread::LockGuard lock = Thread::LockGuard(_server->mutex);
      if (!--thread->sockets_count_) {
        _server->removeThread(thread);
        thread->destroy();
      }
    }
  });

  if (encrypt) _server->setTlsContext(tcpSocket, _server->tlsContext);

  tcpSocket->initServerConnection();
  tcpSocket->setDescriptor(socketDescriptor);

  lsTrace("new connection: " + tcpSocket->peerAddress() + ":" + std::to_string(tcpSocket->peerPort()));
}
