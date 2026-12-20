/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <ares.h>
#include <cstring>
#include <unordered_map>

#include "core/AbstractThread.h"
#include "core/LogStream.h"
#include "AddressResolver.h"

#ifdef _WIN32
static struct _ares_library {
  _ares_library() { ares_library_init(ARES_LIB_INIT_ALL); }
  ~_ares_library() { ares_library_cleanup(); }
} _ares_library;
#endif

using namespace AsyncFw;

struct AddressResolver::Private {
  Private(AddressResolver *ar, const std::vector<std::string> &servers) : ar(ar) {
    thread = AbstractThread::current();
    memset(&options, 0, sizeof(options));
    options.sock_state_cb_data = this;
    options.sock_state_cb = [](void *data, ares_socket_t s, int read, int write) {
      lsTrace("change state fd {} read:{} write:{}", s, read, write);
      auto p = static_cast<Private *>(data);
      auto it = p->events.find(s);
      const bool tracked = it != p->events.end();
      const AbstractThread::PollEvents cur = tracked ? it->second : AbstractThread::PollNo;
      AbstractThread::PollEvents e = ((read) ? AbstractThread::PollIn : AbstractThread::PollNo) | ((write) ? AbstractThread::PollOut : AbstractThread::PollNo);
      if (static_cast<uint16_t>(e) == AbstractThread::PollNo) {
        if (!tracked) return;
        p->thread->removePollDescriptor(s);
        p->events.erase(it);
        const ares_fd_events_t _ae = {s, ARES_FD_EVENT_NONE};
        ares_process_fds(p->channel, &_ae, 1, 0);
        return;
      }
      if (!tracked) {
        p->events[s] = e;
        p->thread->appendPollTask(s, e, [fd = s, ch = static_cast<Private *>(data)->channel](int _e) {
          lsDebug("poll event: {}, fd: {}", _e, fd);
          unsigned int _v = 0;
          if (_e & AbstractThread::PollIn) _v |= ARES_FD_EVENT_READ;
          if (_e & AbstractThread::PollOut) _v |= ARES_FD_EVENT_WRITE;
          const ares_fd_events_t _ae = {fd, _v};
          ares_process_fds(ch, &_ae, 1, 0);
        });
        lsTrace() << "append poll descriptor" << s;
        return;
      }
      if (cur != static_cast<uint16_t>(e)) {
        p->events[s] = e;
        p->thread->modifyPollDescriptor(s, e);
      }
    };
    int status = ares_init_options(&channel, &options, ARES_OPT_SOCK_STATE_CB);
    if (status != ARES_SUCCESS) lsError("Ares options init: {}", ares_strerror(status));
    if (!servers.empty()) {
      std::string csv;
      for (size_t i = 0; i < servers.size(); ++i) {
        if (i) csv += ',';
        csv += servers[i];
      }
      int rc = ares_set_servers_csv(channel, csv.c_str());
      if (rc != ARES_SUCCESS) lsError("Ares set servers csv: {}", ares_strerror(rc));
    }
    lsTrace();
  }

  ~Private() {
    if (tid >= 0) {
      thread->removeTimer(tid);
      tid = -1;
    }
    ares_destroy(channel);
    lsTrace();
  }

  std::unordered_map<ares_socket_t, AbstractThread::PollEvents> events;
  ares_channel channel;
  ares_options options;
  AbstractThread *thread;
  AddressResolver *ar;
  int tid = -1;
};

AddressResolver::AddressResolver(const std::vector<std::string> &servers) : private_(*new Private(this, servers)) { lsTrace(); }

AddressResolver::~AddressResolver() {
  destroying();
  delete &private_;
  lsTrace();
}
void AddressResolver::resolve(const std::string &name, Family family, int timeout) {
  if (private_.tid >= 0) {
    lsWarning() << "rejected, resolve still in progress";
    return;
  }
  private_.tid = private_.thread->appendTimerTask(timeout, [this]() { ares_cancel(private_.channel); });

  struct ares_addrinfo_hints hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = family;
  hints.ai_flags = ARES_AI_CANONNAME;
  //hints.ai_socktype = SOCK_STREAM;

  ares_getaddrinfo(private_.channel, name.c_str(), nullptr, &hints, [](void *data, int status, int, struct ares_addrinfo *result) {
    static_cast<Private *>(data)->thread->removeTimer(static_cast<Private *>(data)->tid);
    static_cast<Private *>(data)->tid = -1;
    std::vector<std::string> _r;
    if (result) {
      lsDebug("Result: {}, name: {}", ares_strerror(status), (result->name) ? result->name : "unknown");
      for (struct ares_addrinfo_node *node = result->nodes; node != nullptr; node = node->ai_next) {
        std::string addr_buf;
        const void *ptr = nullptr;
        if (node->ai_family == AF_INET) {
          const struct sockaddr_in *in_addr = (const struct sockaddr_in *)((void *)node->ai_addr);
          ptr = &in_addr->sin_addr;
          addr_buf.resize(INET_ADDRSTRLEN);
        } else if (node->ai_family == AF_INET6) {
          const struct sockaddr_in6 *in_addr = (const struct sockaddr_in6 *)((void *)node->ai_addr);
          ptr = &in_addr->sin6_addr;
          addr_buf.resize(INET6_ADDRSTRLEN);
        } else continue;

        ares_inet_ntop(node->ai_family, ptr, addr_buf.data(), addr_buf.size());
        addr_buf.resize(strlen(addr_buf.data()));
        _r.push_back(addr_buf);
      }
      ares_freeaddrinfo(result);
    } else lsWarning("Result: {}", ares_strerror(status));
    static_cast<Private *>(data)->ar->completed(status, _r);
  }, &private_);
}

CoroutineAwait<AddressResolver::Result> AddressResolver::coResolve(const std::string &name, Family family, int timeout) {
  return CoroutineAwait<Result>([this, name, family, timeout](AsyncFw::CoroutineHandle h) {
    if (private_.tid >= 0) {
      lsWarning() << "rejected, resolve still in progress";
      h.promise().setData({});
      h.resume();
      return;
    }
    FunctionConnectionGuardList *_gl = new FunctionConnectionGuardList;
    *_gl += completed.connect<AsyncFw::AbstractFunctionConnector::Connection::Direct>([h, _gl](int, const std::vector<std::string> &list) {
      delete _gl;
      h.promise().setData(list);
      h.promise().resume_queued();
    });
    *_gl += destroying.connect<AsyncFw::AbstractFunctionConnector::Connection::Direct>([h, _gl]() {
      delete _gl;
      h.destroy();
    });
    resolve(name, family, timeout);
  });
}
