/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

//! [snippet]
#include <charconv>
#include <cstdio>
#include <AsyncFw/MainThread>
#include <AsyncFw/HttpServer>
#include <AsyncFw/Log>
#include <AsyncFw/Timer>
#include <AsyncFw/Version>

using namespace AsyncFw;

namespace {

std::string jsonEscape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

std::string messageToJson(uint64_t idx, const LogStream::Message &m) {
  uint8_t lvl = m.type & 0x07;
  uint8_t col = m.type & 0xF0;
  std::string json = "{";
  json += "\"id\":" + std::to_string(idx) + ",";
  json += "\"time\":\"" + jsonEscape(LogStream::timeString(m.time, {"%Y-%m-%d %H:%M:%S", true})) + "\",";
  json += "\"level\":" + std::to_string(lvl) + ",";
  json += "\"color\":" + std::to_string(col) + ",";
  json += "\"levelName\":\"" + LogStream::levelName(lvl) + "\",";
  json += "\"name\":\"" + jsonEscape(m.name) + "\",";
  json += "\"text\":\"" + jsonEscape(m.string) + "\",";
  json += "\"note\":\"" + jsonEscape(m.note) + "\"";
  json += "}";
  return json;
}

std::string batchToJson(Log *log, const Rrd::ItemList &items, uint64_t firstIdx, bool reset = false) {
  std::string json = reset ? "{\"reset\":true,\"items\":[" : "{\"reset\":false,\"items\":[";
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i) json += ',';
    json += messageToJson(firstIdx + i, log->messageFromRrdItem(items[i]));
  }
  json += "]}";
  return json;
}

constexpr std::string_view kIndexHtml = R"HTML(<!DOCTYPE html>
<html lang="ru">
<head>
<meta charset="utf-8">
<title>AsyncFw Log Viewer</title>
<style>
  body { margin: 0; font: 13px/1.45 monospace; background: #181a1f; color: #dcdfe4; }
  header { position: sticky; top: 0; background: #21252b; padding: 10px 16px; border-bottom: 1px solid #333; display: flex; gap: 12px; align-items: center; }
  select, input, button { background: #282c34; color: #dcdfe4; border: 1px solid #3e4451; padding: 4px 8px; border-radius: 4px; font: inherit; }
  button { cursor: pointer; }
  #status { margin-left: auto; font-weight: bold; }
  #log { padding: 8px 16px; white-space: pre-wrap; word-break: break-word; }
  .row { padding: 2px 4px; border-bottom: 1px solid #22262e; }
  .note { display: block; color: #5c6370; font-size: 11px; font-style: italic; }
</style>
</head>
<body>
<header>
  <strong>AsyncFw Log</strong>
  <label>Уровень:
    <select id="maxLevel">
      <option value="7" selected>All (Trace)</option>
      <option value="6">Debug</option>
      <option value="5">Info</option>
      <option value="4">Notice</option>
      <option value="3">Warning</option>
      <option value="2">Error</option>
    </select>
  </label>
  <input id="filter" type="text" placeholder="Фильтр по тексту или модулю...">
  <button id="clearBtn">Очистить экран</button>
  <label><input id="autoScroll" type="checkbox" checked> Автопрокрутка</label>
  <span id="status">Connecting...</span>
</header>
<div id="log"></div>
<script>
const logEl = document.getElementById('log');
const statusEl = document.getElementById('status');
const maxLevelEl = document.getElementById('maxLevel');
const filterEl = document.getElementById('filter');
const autoScrollEl = document.getElementById('autoScroll');
const items = [];
let lastId = 0;

const COLOR_MAP = {
  0x10: '#ffffff', 0x20: '#abb2bf', 0x30: '#636d83', 0x40: '#ff6b6b',
  0x50: '#98c379', 0x60: '#61afef', 0x70: '#56b6c2', 0x80: '#e06ce0',
  0x90: '#ffd166', 0xa0: '#e06c75', 0xb0: '#7bc96f', 0xc0: '#4d9de0',
  0xd0: '#3aa6b9', 0xe0: '#c678dd', 0xf0: '#e5c07b'
};

const ANSI_MAP = {
  '1;37': COLOR_MAP[0x10], '0;37': COLOR_MAP[0x20], '1;30': COLOR_MAP[0x30],
  '1;31': COLOR_MAP[0x40], '1;32': COLOR_MAP[0x50], '1;34': COLOR_MAP[0x60],
  '1;36': COLOR_MAP[0x70], '1;35': COLOR_MAP[0x80], '1;33': COLOR_MAP[0x90],
  '0;31': COLOR_MAP[0xa0], '0;32': COLOR_MAP[0xb0], '0;34': COLOR_MAP[0xc0],
  '0;36': COLOR_MAP[0xd0], '0;35': COLOR_MAP[0xe0], '0;33': COLOR_MAP[0xf0]
};

const LEVEL_FALLBACK = [
  COLOR_MAP[0x40], COLOR_MAP[0x40], COLOR_MAP[0xa0], COLOR_MAP[0xc0],
  COLOR_MAP[0x50], COLOR_MAP[0xb0], COLOR_MAP[0xf0], COLOR_MAP[0x20]
];

function stripAnsi(str) {
  return str.replace(/\x1b\[[0-9;]*m/g, '');
}

function appendColoredText(parent, text, baseColor) {
  const re = /\x1b\[([0-9;]*)m/g;
  let last = 0;
  let curColor = null;
  let match;
  while ((match = re.exec(text)) !== null) {
    if (match.index > last) {
      const chunk = text.slice(last, match.index);
      if (curColor && curColor !== baseColor) {
        const span = document.createElement('span');
        span.style.color = curColor;
        span.textContent = chunk;
        parent.appendChild(span);
      } else {
        parent.appendChild(document.createTextNode(chunk));
      }
    }
    const code = match[1];
    curColor = (code === '0' || code === '') ? null : (ANSI_MAP[code] || curColor);
    last = re.lastIndex;
  }
  if (last < text.length) {
    const tail = text.slice(last);
    if (curColor && curColor !== baseColor) {
      const span = document.createElement('span');
      span.style.color = curColor;
      span.textContent = tail;
      parent.appendChild(span);
    } else {
      parent.appendChild(document.createTextNode(tail));
    }
  }
}

function render() {
  const maxLvl = Number(maxLevelEl.value);
  const q = filterEl.value.toLowerCase();
  const frag = document.createDocumentFragment();
  for (const m of items) {
    if (m.level > maxLvl) continue;
    const plainText = stripAnsi(m.text);
    if (q && !m.name.toLowerCase().includes(q) && !plainText.toLowerCase().includes(q)) continue;

    const baseColor = COLOR_MAP[m.color] || LEVEL_FALLBACK[m.level] || '#dcdfe4';
    const div = document.createElement('div');
    div.className = 'row';
    div.style.color = baseColor;

    div.appendChild(document.createTextNode(`[${m.id}] ${m.time} ${m.levelName.toUpperCase()}: ${m.name} -> `));
    appendColoredText(div, m.text, baseColor);

    if (m.note) {
      const span = document.createElement('span');
      span.className = 'note';
      span.textContent = m.note;
      div.appendChild(span);
    }
    frag.appendChild(div);
  }
  logEl.replaceChildren(frag);
  if (autoScrollEl.checked) window.scrollTo(0, document.body.scrollHeight);
}

maxLevelEl.onchange = render;
filterEl.oninput = render;
document.getElementById('clearBtn').onclick = () => { items.length = 0; render(); };

function connect() {
  const proto = location.protocol === 'https:' ? 'wss://' : 'ws://';
  const query = lastId > 0 ? `?from=${lastId + 1}` : '';
  const ws = new WebSocket(proto + location.host + '/ws' + query);
  ws.onopen = () => { statusEl.textContent = 'Connected'; statusEl.style.color = '#98c379'; };
  ws.onclose = () => { statusEl.textContent = 'Disconnected (reconnecting...)'; statusEl.style.color = '#e06c75'; setTimeout(connect, 1500); };
  ws.onmessage = (ev) => {
    const data = JSON.parse(ev.data);
    if (data.reset) {
      items.length = 0;
      lastId = 0;
    }
    let added = false;
    for (const m of data.items) {
      if (m.id <= lastId) continue;
      items.push(m);
      lastId = m.id;
      added = true;
    }
    if (!added && !data.reset) return;
    if (items.length > 2000) items.splice(0, items.length - 2000);
    render();
  };
}
connect();
</script>
</body>
</html>)HTML";

constexpr std::string_view kFaviconSvg = R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32">)SVG"
                                         R"SVG(<rect width="32" height="32" rx="7" fill="#21252b"/>)SVG"
                                         R"SVG(<path d="M10 8v16h12" stroke="#98c379" stroke-width="4" fill="none" stroke-linecap="round" stroke-linejoin="round"/>)SVG"
                                         R"SVG(</svg>)SVG";

const std::vector<uint8_t> kFaviconData(kFaviconSvg.begin(), kFaviconSvg.end());

// Minimal RFC 6455 client used by --tst mode.
// Server->client frames are never masked (RFC 6455 §5.1); a masked frame
// is a protocol violation and terminates the connection.
// Fragmentation (opcode 0x0) is not supported: HttpServer always sends
// complete TEXT/BINARY frames.
class WsClient : public AbstractSocket {
public:
  // NOTE: the string_view points into buf_ and is valid only for the
  // duration of the synchronous slot invocation.
  FunctionConnector<std::string_view>::Protected<WsClient> received;

  void start(const std::string &addr, uint16_t port) { connect(addr, port); }

protected:
  void stateEvent() override {
    if (state_ != Active) return;
    write(
        "GET /ws HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n");
  }

  void readEvent() override {
    buf_ += read();

    // Drain everything accumulated in buf_: one read() may carry the
    // handshake tail plus several frames, or a partial frame.
    for (;;) {
      std::string_view sv = buf_.view();

      if (!upgraded_) {
        std::size_t p = sv.find("\r\n\r\n");
        if (p == std::string_view::npos) return;
        if (sv.substr(0, p).find(" 101 ") == std::string_view::npos) {
          logError() << "WsClient: handshake failed";
          disconnect();
          return;
        }
        upgraded_ = true;
        buf_.erase(buf_.begin(), buf_.begin() + p + 4);
        continue;  // a frame may already sit in the same read()
      }

      if (sv.size() < 2) return;

      const uint8_t b0 = static_cast<uint8_t>(sv[0]);
      const uint8_t b1 = static_cast<uint8_t>(sv[1]);
      const uint8_t opcode = b0 & 0x0F;
      const bool fin = (b0 & 0x80) != 0;

      if (b1 & 0x80) {  // MASK: server->client frames must not be masked
        logError() << "WsClient: masked frame from server";
        disconnect();
        return;
      }

      std::size_t off = 2;
      std::size_t len = b1 & 0x7F;

      if (len == 126) {
        if (sv.size() < 4) return;
        len = (static_cast<std::size_t>(static_cast<uint8_t>(sv[2])) << 8) | static_cast<std::size_t>(static_cast<uint8_t>(sv[3]));
        off = 4;
      } else if (len == 127) {
        if (sv.size() < 10) return;
        if (static_cast<uint8_t>(sv[2]) & 0x80) {  // MSB must be 0
          logError() << "WsClient: invalid 64-bit payload length";
          disconnect();
          return;
        }
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | static_cast<std::size_t>(static_cast<uint8_t>(sv[2 + i]));
        off = 10;
      }

      // sv.size() >= off is guaranteed by the checks above, so this
      // subtraction cannot underflow and off + len cannot overflow.
      if (len > sv.size() - off) return;  // incomplete payload, wait for more

      if (opcode == 0x8) {  // CLOSE
        buf_.erase(buf_.begin(), buf_.begin() + off + len);
        disconnect();
        return;
      }

      if (opcode == 0x9 || opcode == 0xA) {  // PING / PONG: skip, no payload delivery
        buf_.erase(buf_.begin(), buf_.begin() + off + len);
        continue;
      }

      if (!fin || (opcode != 0x1 && opcode != 0x2)) {
        logError() << "WsClient: unsupported frame, opcode:" << opcode << "fin:" << fin;
        disconnect();
        return;
      }

      // Emit before erase: the slot sees a valid view into buf_.
      received(sv.substr(off, len));
      buf_.erase(buf_.begin(), buf_.begin() + off + len);

      // A slot may have called disconnect()/close().
      if (state_ != Active) return;
    }
  }

private:
  DataArray buf_;
  bool upgraded_ = false;
};

}  // namespace

int main(int argc, char *argv[]) {
  bool tst = argc == 2 && std::string_view(argv[1]) == "--tst";

  Thread logThread {"LogThread"};
  logThread.start();
  logThread.invoke([]() {
    Log *log = Instance<Log>::create(1000);
    log->setLevel(LogStream::Trace);
    log->setConsoleLevel(LogStream::Info);
  }, true);

  Log *log = Log::instance();

  HttpServer http;
  uint64_t sentIndex = 1;

  http.addRoute("/", HttpServer::Request::Method::Get, [](const HttpServer::Request &req) {
    auto *resp = req.response();
    resp->setMimeType("text/html; charset=utf-8");
    resp->setContent(DataArray(kIndexHtml.begin(), kIndexHtml.end()));
    resp->send();
  });

  http.addRoute("/favicon.ico", HttpServer::Request::Method::Get, [](const HttpServer::Request &req) {
    auto *resp = req.response();
    resp->setMimeType("image/svg+xml");
    resp->addHeader("Cache-Control: public, max-age=86400");
    resp->setContent(kFaviconData);
    resp->send();
  });

  http.addRoute("/ws", HttpServer::Request::Method::Get, [&http, log](const HttpServer::Request &req) {
    uint64_t from = 1;
    std::string fromParam = req.queryItemValue("from");
    if (!fromParam.empty()) {
      uint64_t parsed = 0;
      auto [ptr, ec] = std::from_chars(fromParam.data(), fromParam.data() + fromParam.size(), parsed);
      if (ec == std::errc() && ptr == fromParam.data() + fromParam.size() && parsed > 0) from = parsed;
    }

    auto *socket = req.response()->socket();
    if (!req.switchingProtocols()) return;

    uint64_t last = log->lastIndex();
    if (last == 0) return;

    bool reset = false;
    if (from > last + 1) {
      from = 1;
      reset = true;
    } else if (from > last) {
      return;
    }

    Rrd::ItemList history;
    uint64_t readLast = log->read(&history, from, 0, nullptr);
    if (history.empty()) return;

    uint64_t first = readLast - history.size() + 1;
    http.webSocketSend(socket, DataArray(batchToJson(log, history, first, reset)), false);
  });

  FunctionConnectionGuard logGuard = log->updated.connect<AbstractFunctionConnector::Connection::Queued>([&http, log, &sentIndex]() {
    uint64_t last = log->lastIndex();
    if (sentIndex > last) return;

    Rrd::ItemList items;
    uint64_t readLast = log->read(&items, sentIndex, 0, nullptr);
    if (items.empty()) return;

    uint64_t first = readLast - items.size() + 1;
    sentIndex = readLast + 1;
    http.sendToWebSockets(batchToJson(log, items, first, false), false);
  });

  if (!http.listen(18080)) {
    logError() << "Failed to listen on port 18080";
    return -1;
  }

  logNotice() << "Version:" << Version::str() << "Git:" << Version::git();

  Timer demoTimer;
  WsClient tstClient;
  Timer::SingleGuard tstTimeout;

  if (tst) {
    tstClient.received.connect([&tstClient, &http](std::string_view payload) {
      logInfo() << "Test client received:" << payload;
      tstClient.disconnect();
      http.close();
      MainThread::exit(payload.find("Version:") != std::string_view::npos ? 0 : -1);
    });
    tstTimeout = Timer::single(1000, []() {
      logError() << "timeout";
      MainThread::exit(-1);
    });
    tstClient.start("127.0.0.1", 18080);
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
