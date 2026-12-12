/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <cstring>
#include "core/LogStream.h"
#include "core/Thread.h"
#include "core/endian.hpp"
#include "DataArraySocket.h"
#include "Rrd.h"
#include "RrdClient.h"

#ifdef EXTEND_RRD_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "core/extend_trace.hpp"

using namespace AsyncFw;
RrdClient::RrdClient(DataArraySocket *socket, const std::vector<Rrd *> &rrd) : rrd_(rrd), tcpSocket(socket), lastTime(rrd.size(), 0) {
  gl_ += socket->received.connect([this](const DataArraySocket::Received da, uint32_t pi) {
    if (pi >= rrd_.size()) {
      lsError() << "received out-of-range pi:" << pi << "rrd_.size():" << rrd_.size();
      return;
    }
    tcpRead(da.get(), pi);
  });

  gl_ += socket->stateChanged.connect([this](AbstractSocket::State _state) {
    if (_state == AbstractSocket::State::Destroy) {
      tcpSocket = nullptr;
      return;
    }
    if (_state == AbstractSocket::State::Active)
      for (std::size_t i = 0; i != rrd_.size(); ++i) request(i);
    else { tcpSocket->thread()->modifyTimer(requestTimerId, 0); }
  });

  requestTimerId = tcpSocket->thread()->appendTimerTask(0, [this]() {
    tcpSocket->thread()->modifyTimer(requestTimerId, 0);
    for (std::size_t i = 0; i != rrd_.size(); ++i) request(i);
  });
  if (tcpSocket->state() == AbstractSocket::State::Active)
    for (std::size_t i = 0; i != rrd_.size(); ++i) request(i);
  lsTrace();
}

RrdClient::~RrdClient() {
  if (tcpSocket && tcpSocket->thread()) tcpSocket->thread()->removeTimer(requestTimerId);
  lsTrace();
}

void RrdClient::connectToHost(const std::string &address, uint16_t port) {
  tcpSocket->thread()->invoke([this, address, port]() { tcpSocket->connect(address, port); });
}

void RrdClient::connectToHost() {
  tcpSocket->thread()->invoke([this]() { tcpSocket->connect(tcpSocket->hostAddress(), tcpSocket->hostPort()); });
}

void RrdClient::disconnectFromHost() {
  tcpSocket->thread()->invoke([this]() { tcpSocket->disconnect(); });
}

bool RrdClient::transmit(const DataArray &da, uint32_t pi) { return tcpSocket->transmit(da, pi); }

void RrdClient::setTlsContext(const TlsContext &context) { tcpSocket->setContext(context); }

void RrdClient::tcpRead(const DataArray *rda, uint32_t n) {
  DataArray _da = DataArray::uncompress(*rda);
  if (_da.empty()) {
    lsError() << "error read log";
    return;
  }
  DataStream _ds(_da);
  uint64_t val;
  DataArrayList list;
  uint64_t dbLastTime;
  _ds >> val;
  _ds >> list;
  _ds >> dbLastTime;

  if (_ds.fail()) {
    lsError() << "error read message list";
    return;
  }

  uint32_t dbSize = rrd_[n]->size();
  if (val < lastTime[n] || val - lastTime[n] > dbSize) {
    rrd_[n]->clear();
    lastTime[n] = (dbLastTime > dbSize) ? dbLastTime - dbSize : 0;
    request(n);
    return;
  }
  if (list.size() > 0) {
    for (std::size_t i = 0; i != list.size(); ++i) rrd_[n]->append(list[i], val - list.size() + i + 1);

    lastTime[n] = val;
    if (val != dbLastTime) {
      request(n);
      return;
    }
  }
  tcpSocket->thread()->modifyTimer(requestTimerId, 1000);
}

void RrdClient::request(int n) {
  DataArray ba;
  ba.resize(8);
  uint64_t _v = endian::to_le<uint64_t>(lastTime[n] + 1);
  std::memcpy(ba.data(), &_v, sizeof(_v));
  tcpSocket->transmit(ba, n);
  trace() << lastTime[n];
}
