/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <random>
#include <algorithm>
#include "core/AbstractThread.h"
#include "core/LogStream.h"
#include "MulticastDns.h"
#include "main/mdns-types.h"

#ifdef EXTEND_MDNS_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "core/extend_trace.hpp"

#undef MDNS_STRING_FORMAT
#define MDNS_STRING_FORMAT(s) std::string(s.str, s.length)
#define MDNS_STRING_VIEW_FORMAT(s) std::string_view(s.str, s.length)

#if defined CHECK_EXECUTION_THREAD
  #define checkCurrentThread() \
    if (AbstractThread::current() != private_.thread) lsError() << "executed from different thread"
  #define checkDifferentThread() \
    if (AbstractThread::current() == private_.thread) lsError() << "executed from own thread"
#else
  #define checkCurrentThread()
  #define checkDifferentThread()
#endif

using namespace AsyncFw;

extern "C" {
int query_callback(int, const struct sockaddr *, size_t, mdns_entry_type_t, uint16_t, uint16_t, uint16_t, uint32_t, const void *, size_t, size_t, size_t, size_t, size_t, void *);
extern mdns_string_t ipv4_address_to_string(char *buffer, size_t capacity, const struct sockaddr_in *addr, size_t addrlen);
extern mdns_string_t ipv6_address_to_string(char *buffer, size_t capacity, const struct sockaddr_in6 *addr, size_t addrlen);
extern mdns_string_t ip_address_to_string(char *buffer, size_t capacity, const struct sockaddr *addr, size_t addrlen);
extern int start_mdns_service(const char *hostname, const char *service_name, int service_port, void *sd_void_ptr);
extern void stop_mdns_service(void *sd_void_ptr, int send_goodbye);
extern int mdns_service_event(int fd, void *sd_void_ptr);
extern int start_mdns_querier(void *qd_void_ptr);
extern void stop_mdns_querier(void *qd_void_ptr);
extern void mdns_querier_event(int fd, void *qd_void_ptr, void *ctx_void_ptr);
extern int send_mdns_query(void *qd_void_ptr, mdns_query_t *query, size_t count);
}

struct MulticastDns::Private {
  service_data_t sd = {};      // Low-level C-responder configuration buffers.
  querier_data_t qd = {};      // Low-level C-browser tracking buffers.
  std::vector<Host> hostList;  // Internal temporary host storage for cache synchronization.
  std::string serviceType;
  std::mutex mutex;
  AbstractThread *thread;
  std::vector<Host> hosts;
  int qtid;
  int queryTimeout;
  int expireTimeout;
};

struct Compare {
  bool operator()(const MulticastDns::Host &h, const std::string &n) const { return h.name.compare(n) < 0; }
};

static std::string hostName(const std::string &raw) {
  size_t _p = raw.find('.');
  if (_p != std::string::npos) { return raw.substr(0, _p); }
  return raw;
}

// Callback handling parsing answers to queries sent
int query_callback(int, const struct sockaddr *from, size_t addrlen, mdns_entry_type_t entry, uint16_t, uint16_t rtype, uint16_t rclass, uint32_t ttl, const void *data, size_t size, size_t name_offset, size_t, size_t record_offset, size_t record_length, void *user_data) {
  QueryContext *ctx = static_cast<QueryContext *>(user_data);
  if (!ctx || !ctx->privData) return 0;
  char addrbuffer[64];
  char namebuffer[256];
  char entrybuffer[256];

  MulticastDns::Private *priv = static_cast<MulticastDns::Private *>(ctx->privData);
  auto &currentHostList = priv->hostList;

  mdns_string_t fromaddrstr = ip_address_to_string(addrbuffer, sizeof(addrbuffer), from, addrlen);

  const char *entrytype = (entry == MDNS_ENTRYTYPE_ANSWER) ? "answer" : ((entry == MDNS_ENTRYTYPE_AUTHORITY) ? "authority" : "additional");
#ifdef LS_NO_TRACE
  (void)fromaddrstr;
  (void)entrytype;
#endif
  mdns_string_t entrystr = mdns_string_extract(data, size, &name_offset, entrybuffer, sizeof(entrybuffer));
  if (rtype == MDNS_RECORDTYPE_PTR) {
    if (MDNS_STRING_VIEW_FORMAT(entrystr) == priv->serviceType) {
      mdns_string_t namestr = mdns_record_parse_ptr(data, size, record_offset, record_length, namebuffer, sizeof(namebuffer));
      std::string name = hostName(MDNS_STRING_FORMAT(namestr));
      std::vector<MulticastDns::Host>::iterator it = std::lower_bound(currentHostList.begin(), currentHostList.end(), name, Compare());
      if (it != currentHostList.end() && (*it).name == name) (*it).ipv4.clear();
      else { currentHostList.insert(it, {name, {}, {}, {}, 0, {}}); }
      trace() << "PTR" << std::endl << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << MDNS_STRING_FORMAT(entrystr) << name;
    } else trace() << "PTR" << std::endl << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << MDNS_STRING_FORMAT(entrystr);
  } else if (rtype == MDNS_RECORDTYPE_SRV) {
    if (MDNS_STRING_VIEW_FORMAT(entrystr).find(priv->serviceType) != std::string::npos) {
      mdns_record_srv_t srv = mdns_record_parse_srv(data, size, record_offset, record_length, namebuffer, sizeof(namebuffer));
      uint16_t port = (ttl) ? srv.port : 0;
      std::string name = hostName(MDNS_STRING_FORMAT(srv.name));
      std::vector<MulticastDns::Host>::iterator it = std::lower_bound(currentHostList.begin(), currentHostList.end(), name, Compare());
      if (it != currentHostList.end() && (*it).name == name) {
        (*it).port = port;
        if (!port) {
          (*it).ipv4.clear();
          (*it).llipv4.clear();
          (*it).misc.clear();
        }
      }
      trace() << "SRV" << std::endl << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << MDNS_STRING_FORMAT(entrystr) << name << port;
    } else trace() << "SRV" << std::endl << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << MDNS_STRING_FORMAT(entrystr);
  } else if (rtype == MDNS_RECORDTYPE_A) {
    struct sockaddr_in addr;
    mdns_record_parse_a(data, size, record_offset, record_length, &addr);
    mdns_string_t addrstr = ipv4_address_to_string(namebuffer, sizeof(namebuffer), &addr, sizeof(addr));
    std::string address = MDNS_STRING_FORMAT(addrstr);
    std::string name = hostName(MDNS_STRING_FORMAT(entrystr));
    std::vector<MulticastDns::Host>::iterator it = std::lower_bound(currentHostList.begin(), currentHostList.end(), name, Compare());
    if (it != currentHostList.end() && (*it).name == name) {
      if ((ntohl(addr.sin_addr.s_addr) & 0xFFFF0000) == 0xA9FE0000) (*it).llipv4 = address;
      else (*it).ipv4 = address;
      lsTrace() << LogStream::Color::DarkGreen << name << (*it).ipv4 << (*it).llipv4 << (*it).misc;
      ctx->resultHost = &(*it);
    }
    trace() << "A" << std::endl << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << MDNS_STRING_FORMAT(entrystr) << MDNS_STRING_FORMAT(addrstr);
  } else if (rtype == MDNS_RECORDTYPE_TXT) {
    if (MDNS_STRING_VIEW_FORMAT(entrystr).find(priv->serviceType) != std::string::npos) {
      mdns_record_txt_t txtbuffer[128];
      size_t parsed = mdns_record_parse_txt(data, size, record_offset, record_length, txtbuffer, sizeof(txtbuffer) / sizeof(mdns_record_txt_t));
      std::string name = hostName(MDNS_STRING_FORMAT(entrystr));
      for (size_t itxt = 0; itxt < parsed; ++itxt) {
        std::string key = MDNS_STRING_FORMAT(txtbuffer[itxt].key);
        if (key != "llip" && key != "misc") continue;
        std::string val = MDNS_STRING_FORMAT(txtbuffer[itxt].value);
        std::vector<MulticastDns::Host>::iterator it = std::lower_bound(currentHostList.begin(), currentHostList.end(), name, Compare());
        if (it != currentHostList.end() && (*it).name == name) {
          if (key == "llip") (*it).llipv4 = val;
          else if (key == "misc") { (*it).misc = val; }
        }
        trace() << "TXT" << std::endl << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << MDNS_STRING_FORMAT(entrystr) << MDNS_STRING_FORMAT(txtbuffer[itxt].key) << "=" << MDNS_STRING_FORMAT(txtbuffer[itxt].value);
      }
    } else trace() << "TXT" << std::endl << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << MDNS_STRING_FORMAT(entrystr);
  } else if (rtype == MDNS_RECORDTYPE_AAAA) {
    trace() << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << "MDNS_RECORDTYPE_AAAA ignored";
  } else lsTrace() << "unknown RECORDTYPE:" << MDNS_STRING_FORMAT(fromaddrstr) << entrytype << MDNS_STRING_FORMAT(entrystr) << rtype << rclass << ttl << record_length;
  return 0;
}

Instance<MulticastDns> MulticastDns::instance_;

MulticastDns::MulticastDns(const std::string &_serviceType) : private_(*new Private()) {
  private_.thread = AbstractThread::current();
  std::ranges::fill(private_.sd.tid, -1);
  setServiceType(_serviceType);
  lsTrace();
}

MulticastDns::~MulticastDns() {
  stopService();
  stopQuerier();
  delete &private_;
  lsTrace();
}

const std::vector<MulticastDns::Host> MulticastDns::hosts() const {
  std::lock_guard<std::mutex> lock(private_.mutex);
  return private_.hosts;
}

int MulticastDns::sendQuery(int seconds) {
  checkCurrentThread();
  if (seconds) {
    std::lock_guard<std::mutex> lock(private_.mutex);
    for (auto &h : private_.hosts) h.expire = std::chrono::steady_clock::time_point {};
  }
  return sendQuery({{"PTR", private_.serviceType}}, seconds);
}

void MulticastDns::setServiceType(const std::string &serviceType) {
  private_.serviceType = serviceType;
  if (!private_.serviceType.empty() && private_.serviceType.c_str()[private_.serviceType.size() - 1] != '.') private_.serviceType += '.';
}

std::string MulticastDns::serviceType() { return private_.serviceType; }

int MulticastDns::sendQuery(const std::vector<std::pair<std::string, std::string>> &list, int seconds) {
  lsTrace("send query");

  private_.hostList.clear();
  mdns_query_t query[16];
  int query_count = 0;
  for (const std::pair<std::string, std::string> &pair : list) {
    query[query_count].name = pair.second.c_str();
    if (pair.first == "PTR") query[query_count].type = MDNS_RECORDTYPE_PTR;
    else if (pair.first == "SRV") query[query_count].type = MDNS_RECORDTYPE_SRV;
    else if (pair.first == "A") query[query_count].type = MDNS_RECORDTYPE_A;
    else if (pair.first == "AAAA") query[query_count].type = MDNS_RECORDTYPE_AAAA;
    else if (pair.first == "TXT") query[query_count].type = MDNS_RECORDTYPE_TXT;
    else query[query_count].type = MDNS_RECORDTYPE_ANY;

    trace() << query[query_count].type << query[query_count].name << pair.first;

    query[query_count].length = strlen(query[query_count].name);
    if ((++query_count) == 16) {
      lsError() << "overflow";
      break;
    }
  }

  int ret = send_mdns_query(&private_.qd, query, query_count);
  if (ret < 0) lsError() << "error send query:" << ret;

  if (!seconds && !private_.queryTimeout) return ret;

  private_.thread->modifyTimer(private_.qtid, ((seconds) ? seconds : private_.queryTimeout) * 1000);

  return ret;
}

bool MulticastDns::serviceRunning() const { return private_.sd.num_sockets > 0; }

bool MulticastDns::startService(const std::string &hostname, const std::string &misc, uint16_t port) {
  checkCurrentThread();
  if (private_.sd.num_sockets > 0) return false;
  std::snprintf(private_.sd.txt_misc_buffer, sizeof(private_.sd.txt_misc_buffer), "%s", misc.c_str());
  lsDebug() << hostname << private_.serviceType << private_.sd.txt_misc_buffer << port;
  int r = start_mdns_service(hostname.c_str(), private_.serviceType.c_str(), port, &private_.sd);
  lsTrace() << r << private_.sd.num_sockets;
  if (r || !private_.sd.num_sockets) return false;
  for (int i = 0; i != private_.sd.num_sockets; ++i) {
    int fd = private_.sd.sockets[i];
    private_.thread->appendPollTask(fd, AbstractThread::PollIn, [this, fd, i](AbstractThread::PollEvents e) {
      if (!serviceRunning()) {
        lsTrace() << "service not running";
        return;
      }
      trace() << "service poll task" << fd;
      if (!(e & AbstractThread::PollIn)) {
        private_.thread->removePollDescriptor(fd);
        lsError() << "service poll descriptor error:" << e;
        return;
      }
      private_.thread->modifyPollDescriptor(fd, AbstractThread::PollNo);  // Temporarily disable fd polling during response delay
      uint16_t _val = ntohl(private_.sd.service_address_llipv4.sin_addr.s_addr) & 0xFFFF;
      if (_val == 0) {
        static thread_local std::mt19937 generator(std::random_device {}());
        static thread_local std::uniform_int_distribution<int> distribution(0, 100);
        _val = 20 + distribution(generator);
      } else _val = 20 + (_val % 101);

      if (private_.sd.tid[i] == -1) {
        private_.sd.tid[i] = private_.thread->appendTimerTask(_val, [this, fd, i]() {
          private_.thread->removeTimer(private_.sd.tid[i]);
          private_.sd.tid[i] = -1;
          if (serviceRunning()) {
            private_.thread->modifyPollDescriptor(fd, AbstractThread::PollIn);  // Re-enable fd polling
            servicePollEvent(fd);
          }
        });
      } else private_.thread->modifyTimer(private_.sd.tid[i], _val);
    });
  }
  return true;
}

void MulticastDns::servicePollEvent(int fd) {
  for (int r;;) {
    r = mdns_service_event(fd, &private_.sd);
    if (r == -2) {
      trace() << LogStream::Color::Blue << "ignore own response" << fd;
      if (::recv(fd, static_cast<char *>(private_.sd.buffer), private_.sd.capacity, 0) <= 0) break;
      continue;
    }
    if (r <= 0) break;
  }
}

void MulticastDns::stopService(bool goodbye) {
  checkCurrentThread();
  if (private_.sd.num_sockets == 0) {
    lsDebug() << LogStream::Color::Blue << "not running";
    return;
  }
  for (int i = 0; i != private_.sd.num_sockets; ++i) {
    if (private_.sd.tid[i] != -1) {
      private_.thread->removeTimer(private_.sd.tid[i]);
      private_.sd.tid[i] = -1;
    }
    private_.thread->removePollDescriptor(private_.sd.sockets[i]);
  }
  stop_mdns_service(&private_.sd, goodbye);
  private_.sd.num_sockets = 0;
}

bool MulticastDns::startQuerier(QuerierMode mode, int queryTimeout, int expireTimeout) {
  checkCurrentThread();
  if (private_.qd.num_sockets > 0) return false;
  private_.qd.mode = mode;
  int r = start_mdns_querier(&private_.qd);
  lsTrace() << r << private_.qd.num_sockets;
  if (r || !private_.qd.num_sockets) return false;
  for (int i = 0; i != private_.qd.num_sockets; ++i) {
    int fd = (private_.qd.sockets)[i];
    private_.thread->appendPollTask(fd, AbstractThread::PollIn, [this, fd](AbstractThread::PollEvents e) {
      trace() << "querier poll task" << fd;
      if (!(e & AbstractThread::PollIn)) {
        private_.thread->removePollDescriptor(fd);
        lsError() << "querier poll descriptor error:" << e;
        return;
      }
      int r;
      char _c;
      do {
        querierPollEvent(fd);
        r = ::recv(fd, &_c, 1, MSG_PEEK);
      } while (r > 0);
    });
  }
  private_.qtid = private_.thread->appendTimerTask(0, [this]() { querierTimerEvent(); });
  private_.queryTimeout = queryTimeout;
  private_.expireTimeout = (expireTimeout) ? expireTimeout : queryTimeout * 2;
  sendQuery();
  return true;
}

bool MulticastDns::startQuerier(int seconds) { return startQuerier(Multicast, seconds); }

void MulticastDns::querierPollEvent(int fd) {
  QueryContext ctx = {};
  ctx.privData = &private_;
  ctx.resultHost = nullptr;
  mdns_querier_event(fd, &private_.qd, &ctx);
  if (ctx.resultHost) {
    auto *_host = static_cast<Host *>(ctx.resultHost);
    for (auto host = private_.hosts.begin(); host != private_.hosts.end();) {
      if (_host->name == host->name) {
        if (*_host == *host) {
          std::lock_guard<std::mutex> lock(private_.mutex);
          host->expire = std::chrono::steady_clock::now() + std::chrono::seconds(private_.expireTimeout);
          return;
        }
        {  //lock scope
          std::lock_guard<std::mutex> lock(private_.mutex);
          lsDebug() << (*host).name << (*host).ipv4 << (*host).llipv4 << (*host).port << (*host).misc << std::endl << _host->name << _host->ipv4 << _host->llipv4 << _host->port << _host->misc;
          *host = *_host;
          host->expire = std::chrono::steady_clock::now() + std::chrono::seconds(private_.expireTimeout);
        }
        hostChanged(*host);
        return;
      }
      host++;
    }
    std::lock_guard<std::mutex> lock(private_.mutex);
    _host->expire = std::chrono::steady_clock::now() + std::chrono::seconds(private_.expireTimeout);
    private_.hosts.push_back(*_host);
    hostAdded(*_host);
  }
  trace() << LogStream::Color::Magenta << fd;
}

void MulticastDns::querierTimerEvent() {
  trace() << LogStream::Color::Magenta << "update";
  update();
  if (private_.queryTimeout) sendQuery();
  else { private_.thread->modifyTimer(private_.qtid, 0); }
}

void MulticastDns::stopQuerier() {
  checkCurrentThread();
  if (private_.qd.num_sockets == 0) {
    lsDebug() << LogStream::Color::Blue << "not running";
    return;
  }
  for (int i = 0; i != private_.qd.num_sockets; ++i) { private_.thread->removePollDescriptor((private_.qd.sockets)[i]); }
  private_.thread->removeTimer(private_.qtid);
  stop_mdns_querier(&private_.qd);
  private_.qd.num_sockets = 0;

  private_.hostList.clear();
  {  //lock scope
    std::lock_guard<std::mutex> lock(private_.mutex);
    for (auto &h : private_.hosts) hostRemoved(h);
    private_.hosts.clear();
  }
}

bool MulticastDns::querierRunning() const { return private_.qd.num_sockets > 0; }

void MulticastDns::update() {
  lsTrace() << LogStream::Color::Magenta << "update";
  std::lock_guard<std::mutex> lock(private_.mutex);
  auto now = std::chrono::steady_clock::now();
  for (auto it = private_.hosts.begin(); it != private_.hosts.end();) {
    if (now >= it->expire) {
      hostRemoved(*it);
      it = private_.hosts.erase(it);
    } else ++it;
  }
}
