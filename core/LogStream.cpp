/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <cstdio>
#include <iostream>
#include <chrono>
#include "init_priority.hpp"
#include "AbstractThread.h"
#include "LogStream.h"

#ifdef EXTEND_LOGSTREAM_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "extend_trace.hpp"

#define LOG_STREAM_CURRENT_TIME (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())

using namespace AsyncFw;

namespace {
struct Data {
  Data() { trace() << "(LogStream)"; }
  ~Data() { trace() << "(LogStream)"; }
  int timeOffset = std::numeric_limits<int>::max();
  LogStream::TimeFormat timeFormat {LOG_STREAM_DEFAULT_TIME_FORMAT, false};
  void (*completed)(const LogStream::Message &, uint8_t) = &LogStream::console_output;
  std::vector<std::string> functionPrefixIgnoreList_;
  std::string senderPrefix_;
};
InitPriority(Data, data, 0);
struct Init {
  Init() { trace() << "(LogStream)"; }
  ~Init() {
    trace() << "(LogStream)";
    if (data.timeOffset == std::numeric_limits<int>::max()) LogStream::setTimeOffset(std::chrono::current_zone()->get_info(std::chrono::system_clock::now()).offset.count());
  }
} _init;
}  // namespace

void LogStream::message(const Message &m, uint8_t f) { data.completed(m, f); }

void LogStream::console_output(const Message &message, uint8_t flags) {
  std::string _message = message.string;
  std::string str;
  if (flags & LOG_STREAM_CONSOLE_COLOR) { str = colorString(static_cast<Color>(message.type & 0xF8)); }
  int i = message.type & 0x07;
  if (flags & LOG_STREAM_CONSOLE_EXTEND) {
    str += timeString(message.time) + " " + levelName(i) + ": ";
    if (!message.name.empty()) { str += message.name; }
    if (!message.string.empty() && !message.name.empty()) {
      if (message.string.find('\n') == std::string::npos) {
        str += " -> " + _message;
      } else {
        str += "\n ";
        size_t _nl = std::count(_message.begin(), _message.end(), '\n');
        str.reserve(str.size() + _message.size() + _nl);
        for (char _c : _message) {
          str.push_back(_c);
          if (_c == '\n') { str.push_back(' '); }
        }
      }
    }
  } else {
    if (message.string.empty() && message.note.empty()) return;
  }
  if (flags & LOG_STREAM_CONSOLE_LINE && !message.note.empty()) {
    if (flags & LOG_STREAM_CONSOLE_COLOR) str += "\x1b[3;90m";
    str += "\n" + message.note;
  }
  if (flags & LOG_STREAM_CONSOLE_COLOR) str += "\x1b[0m";

  str.push_back('\n');

  FILE *out = (i != Info && i != Notice) ? stderr : stdout;
#ifndef _WIN32
  flockfile(out);
  std::fwrite(str.data(), 1, str.size(), out);
  if (flags & LOG_STREAM_FLUSH) std::fflush(out);
  funlockfile(out);
#else
  _lock_file(out);
  std::fwrite(str.data(), 1, str.size(), out);
  if (flags & LOG_STREAM_FLUSH) std::fflush(out);
  _unlock_file(out);
#endif
}

LogStream::Message::Message(uint8_t type, const std::string &name, const std::string &string, const std::string &note) : type(type), name(name), string(string), note(note) { time = LOG_STREAM_CURRENT_TIME; }

LogStream::TimeFormat::TimeFormat() {
  show_ms = false;
  empty_ = true;
}

LogStream::TimeFormat::TimeFormat(const std::string &_string, bool _show_ms) {
  str = _string;
  show_ms = _show_ms;
  empty_ = false;
}

void LogStream::setTimeFormat(const std::string &_string, bool _show_ms) {
  data.timeFormat.str = _string;
  data.timeFormat.show_ms = _show_ms;
}

void LogStream::setTimeOffset(int seconds) { data.timeOffset = seconds * 1000; }

void LogStream::setCompleted(void (*completed)(const Message &, uint8_t)) { data.completed = completed; }

void LogStream::setFunctionPrefixIgnoreList(const std::vector<std::string> &list) { data.functionPrefixIgnoreList_ = list; }

void LogStream::setSenderPrefix(const std::string &prefix) { data.senderPrefix_ = prefix; }

std::string LogStream::sender(const char *function) {
  if (!function) return "Unknown";
  std::string_view str(function);
  if (str.find("{anonymous}") != std::string_view::npos) return "Anonymous";
  if (size_t pos = str.find_first_of('<'); pos != std::string_view::npos) { str = str.substr(0, pos); }
  if (size_t pos = str.find_first_of('('); pos != std::string_view::npos) { str = str.substr(0, pos); }
  if (size_t pos = str.find_last_of(' '); pos != std::string_view::npos) { str = str.substr(pos + 1); }
  for (const std::string &_str : data.functionPrefixIgnoreList_) {
    if (str.starts_with(_str)) {
      str.remove_prefix(_str.size());
      break;
    }
  }
  if (size_t pos = str.find_first_of("::"); pos != std::string_view::npos) {
    str = str.substr(0, pos);
  } else return "Application";
  return std::string(str);
}

std::string LogStream::timeString(const uint64_t _time, const TimeFormat &_format) {
  int _e = errno;
  std::string _r;
  const TimeFormat &_f = (_format.empty()) ? data.timeFormat : _format;
  if (data.timeOffset == std::numeric_limits<int>::max()) {
    if (!_f.show_ms) {
      std::chrono::zoned_time _zt {std::chrono::current_zone(), std::chrono::sys_time<std::chrono::seconds> {std::chrono::seconds(_time / 1000)}};
      _r = std::vformat("{:" + _f.str + '}', std::make_format_args(_zt));
    } else {
      std::chrono::zoned_time _zt {std::chrono::current_zone(), std::chrono::sys_time<std::chrono::milliseconds> {std::chrono::milliseconds(_time)}};
      _r = std::vformat("{:" + _f.str + '}', std::make_format_args(_zt));
    }
  } else {
    if (!_f.show_ms) {
      std::chrono::time_point tp = std::chrono::sys_time<std::chrono::seconds> {std::chrono::seconds((_time + data.timeOffset) / 1000)};
      _r = std::vformat("{:" + _f.str + '}', std::make_format_args(tp));
    } else {
      std::chrono::time_point tp = std::chrono::sys_time<std::chrono::milliseconds> {std::chrono::milliseconds(_time + data.timeOffset)};
      _r = std::vformat("{:" + _f.str + '}', std::make_format_args(tp));
    }
  }
  errno = _e;
  return _r;
}

std::string LogStream::currentTimeString(const TimeFormat &format) { return timeString(LOG_STREAM_CURRENT_TIME, format); }

std::string LogStream::levelName(uint8_t l) {
  if (l == Trace) return "trace";
  else if (l == Debug) return "debug";
  else if (l == Info) return "info";
  else if (l == Notice) return "notice";
  else if (l == Warning) return "warning";
  else if (l == Error) return "error";
  else if (l == Alert) return "alert";
  else if (l == Emergency) return "emergency";
  return "unknown";
}

std::string LogStream::colorString(Color c) {
  if (c == White) return "\x1b[1;37m";
  else if (c == Gray) return "\x1b[0;37m";
  else if (c == Black) return "\x1b[1;30m";
  else if (c == Red) return "\x1b[1;31m";
  else if (c == Green) return "\x1b[1;32m";
  else if (c == Blue) return "\x1b[1;34m";
  else if (c == Cyan) return "\x1b[1;36m";
  else if (c == Magenta) return "\x1b[1;35m";
  else if (c == Yellow) return "\x1b[1;33m";
  else if (c == DarkRed) return "\x1b[0;31m";
  else if (c == DarkGreen) return "\x1b[0;32m";
  else if (c == DarkBlue) return "\x1b[0;34m";
  else if (c == DarkCyan) return "\x1b[0;36m";
  else if (c == DarkMagenta) return "\x1b[0;35m";
  else if (c == DarkYellow) return "\x1b[0;33m";
  return {};
}

LogStream::LogStream(uint8_t type, const char *function, const char *file, int line, uint8_t flags) : type(type), file(file), line(line), flags(flags) {
  if (!data.senderPrefix_.empty()) name = data.senderPrefix_;
  if (flags & 0x0001) name += sender(function);
  else { name += function; }
}

LogStream::~LogStream() {
  if ((type & 0x07) == Emergency) {
    data.completed({type, name, ((flags & 0x8000) ? stream.str() : ""), std::string(file) + ":" + std::to_string(line)}, flags | LOG_STREAM_FLUSH);
    std::cerr << "\n[FATAL] Log Level Emergency: Runtime termination triggered at " << file << ":" << line << "\n";
    std::terminate();
  }
  data.completed({type, name, ((flags & 0x8000) ? stream.str() : ""), std::string(file) + ":" + std::to_string(line)}, flags);
}

LogStream &LogStream::operator<<(decltype(std::endl<char, std::char_traits<char>>) &) {
  stream << std::endl;
  flags &= ~0x4000;
  return *this;
}

LogStream &LogStream::operator<<(const Color val) {
  if (!(flags & 0x04)) return *this;
  if (val == Default) {
    if (flags & 0x0100) {
      stream << colorString(static_cast<Color>(type & 0xf0));
      flags &= ~0x0100;
    }
    return *this;
  }
  stream << colorString(val);
  flags |= 0x0100;
  return *this;
}

LogStream &LogStream::operator<<(int8_t val) {
  before();
  stream << static_cast<int>(val);
  after();
  return *this;
}

LogStream &LogStream::operator<<(uint8_t val) {
  before();
  stream << static_cast<unsigned int>(val);
  after();
  return *this;
}

LogStream &LogStream::operator<<(const char *val) {
  before();
  if (!val) stream << "nullptr";
  else if (*val == 0) stream << "\"\"";
  else stream << val;
  after();
  return *this;
}

LogStream &LogStream::operator<<(char *val) {
  before();
  if (!val) stream << "nullptr";
  else if (*val == 0) stream << "\"\"";
  else stream << val;
  after();
  return *this;
}

LogStream &LogStream::output(const std::string &msg) {
  before();
  stream << msg;
  after();
  return *this;
}

LogStream &LogStream::space() {
  flags |= 0x02;
  return *this;
}

LogStream &LogStream::nospace() {
  flags &= ~0x02;
  return *this;
}

LogStream &LogStream::flush() {
  flags |= LOG_STREAM_FLUSH;
  return *this;
}

void LogStream::before() {
  if ((flags & 0x4002) == 0x4002 && !stream.view().ends_with('\n')) stream << ' ';
}

void LogStream::after() { flags |= 0xC000; }
