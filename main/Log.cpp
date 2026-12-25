/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <chrono>
#include "core/DataArray.h"
#include "core/console_msg.hpp"
#include "core/Thread.h"
#include "Log.h"

#ifdef EXTEND_LOG_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "core/extend_trace.hpp"

#define LOG_CURRENT_TIME (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())

using namespace AsyncFw;

AbstractLog::~AbstractLog() {}

void AbstractLog::flush() {
  Message m;
  for (;;) {
    {  //lock scope
      AbstractThread::LockGuard lock = thread_->lockGuard();
      if (messages.empty()) break;
      m = messages.front();
      messages.pop();
    }
    process(m);
  }
}

void AbstractLog::finality() {
  trace() << thread_->name();
  AbstractLog::flush();
  if (hideDuplicates) {
    for (int i = 0; i != _messages_; ++i) {
      stopTimer(&lastMessages[i].timerId);
      if (lastMessages[i].count > 1 && lastMessages[i].count != 10000) { output({lastMessages[i].message.type, lastMessages[i].message.name, "Repeated message " + std::to_string(lastMessages[i].count) + " times (last: " + std::to_string(LOG_CURRENT_TIME - lastMessages[i].message.time) + "ms ago): " + (lastMessages[i].message.string.empty() ? "Empty message" : lastMessages[i].message.string), lastMessages[i].message.note}); }
    }
  }
  lsTrace();
}

void AbstractLog::append(uint8_t type, const std::string &message, const std::string &sender, const std::string &note) { append({type, sender, message, note}); }

void AbstractLog::setExtendOut(bool b) {
  auto _f = [this, b]() { (b) ? flags |= LOG_STREAM_CONSOLE_EXTEND : flags &= ~LOG_STREAM_CONSOLE_EXTEND; };
  if (thread_ != Thread::current()) thread_->invoke(_f, true);
  else _f();
}

void AbstractLog::setColorOut(bool b) {
  auto _f = [this, b]() { (b) ? flags |= LOG_STREAM_CONSOLE_COLOR : flags &= ~LOG_STREAM_CONSOLE_COLOR; };
  if (thread_ != Thread::current()) thread_->invoke(_f, true);
  else _f();
}

void AbstractLog::setNotesOut(bool b) {
  auto _f = [this, b]() { (b) ? flags |= LOG_STREAM_CONSOLE_LINE : flags &= ~LOG_STREAM_CONSOLE_LINE; };
  if (thread_ != Thread::current()) thread_->invoke(_f, true);
  else _f();
}

void AbstractLog::setHideDuplicates(bool b) {
  auto _f = [this, b]() { hideDuplicates = b; };
  if (thread_ != Thread::current()) thread_->invoke(_f, true);
  else _f();
}

void AbstractLog::setLevel(int i) { level.store(i, std::memory_order_relaxed); }

void AbstractLog::setConsoleLevel(int i) { consoleLevel.store(i, std::memory_order_relaxed); }

void AbstractLog::setFilter(const std::vector<std::string> &f) {
  AbstractThread::LockGuard lock = thread_->lockGuard();
  filter = f;
}

void AbstractLog::append(const Message &m) {
  int i = m.type & 0x07;
  if (i > level.load(std::memory_order_relaxed) && i > consoleLevel.load(std::memory_order_relaxed)) return;
  int size;
  {  //lock scope
    AbstractThread::LockGuard lock = thread_->lockGuard();
    if (!filter.empty()) {
      bool b = false;
      for (const std::string &str : filter) {
        if (m.name == str) {
          b = true;
          break;
        }
      }
      if (!b) return;
    }
    size = messages.size();
    if (size >= queueLimit) {
      console_msg("AbstractLog", "many messages in queue");
#ifndef LS_NO_TRACE
      console_msg("AbstractLog", m.string);
#endif
      return;
    }
    messages.push(m);
  }

  if (size == 0)
    thread_->invoke([this]() {
      flush();
      if (hideDuplicates) {
        for (int i = 0; i != _messages_; ++i) {
          if (!lastMessages[i].marked) continue;
          lastMessages[i].marked = false;
          startTimer(&lastMessages[i].timerId, 1500);
        }
      }
    });
}

void AbstractLog::process(const Message &m) {
  LastMessage *l = &lastMessages[m.type & 0x07];
  if (hideDuplicates) {
    if (m == l->message) {
      if (l->count < 10000) {
        if (++l->count % 1000 == 0 || l->count == 100 || l->count == 10) {
          if (l->count == 10000) {
            l->marked = false;
            startTimer(&l->timerId, 30000);
            output({m.time, l->message.type, l->message.name, "Repeated message " + std::to_string(l->count) + " or more times: " + (l->message.string.empty() ? "Empty message" : l->message.string), l->message.note});
            return;
          }
          output({m.time, l->message.type, l->message.name, "Repeated message " + std::to_string(l->count) + " times: " + (l->message.string.empty() ? "Empty message" : l->message.string), l->message.note});
        }
      }
      l->marked = true;
      l->message.time = m.time;
      return;
    }
    if (l->count > 1 && l->count <= 10000 && l->count % 1000 != 0 && l->count != 100 && l->count != 10) output({m.time, l->message.type, l->message.name, "Repeated message " + std::to_string(l->count) + " times: " + (l->message.string.empty() ? "Empty message" : l->message.string), l->message.note});
    stopTimer(&l->timerId);
    output(m);
    l->message = m;
    l->count = 1;
    l->marked = true;
    return;
  }
  output(m);
}

void AbstractLog::output(const Message &m) {
  if ((m.type & 0x0F) <= consoleLevel.load(std::memory_order_relaxed)) LogStream::console_output(m, flags);
}

void AbstractLog::timerTask(int timerId) {
  if (hideDuplicates) {
    for (int i = 0; i != _messages_; ++i) {
      if (lastMessages[i].timerId != timerId) continue;
      stopTimer(&lastMessages[i].timerId);
      int count = lastMessages[i].count;
      if (count > 1 && count % 1000 && count != 100 && count != 10) output({lastMessages[i].message.type, lastMessages[i].message.name, "Repeated message " + std::to_string(lastMessages[i].count) + " times (last: " + std::to_string(LOG_CURRENT_TIME - lastMessages[i].message.time) + "ms ago): " + (lastMessages[i].message.string.empty() ? "Empty message" : lastMessages[i].message.string), lastMessages[i].message.note});
      lastMessages[i].message = {};
      lastMessages[i].count = 0;
      return;
    }
  }
}

void AbstractLog::startTimer(int *timerId, int msec) {
  if (*timerId >= 0) thread_->removeTimer(*timerId);
  *timerId = thread_->appendTimerTask(msec, [this, timerId]() { timerTask(*timerId); });
}

void AbstractLog::stopTimer(int *timerId) {
  if (*timerId >= 0) {
    thread_->removeTimer(*timerId);
    *timerId = -1;
  }
}

void Log::Instance::created() {
  LogStream::setCompleted(&lsAppend);
  AbstractInstance::created();
  lsTrace();
}

Log::Instance Log::instance_;

Log::Log(int size, const std::string &name) : Rrd(size, name), AbstractLog() {
  thread_ = Rrd::thread_;

  tdg = thread_->destroying.connect([this]() {
    lsDebug() << LogStream::Color::DarkRed << "log thread destroying, finalize logger";
    finality();
  });

  autoSave = (size && !name.empty()) ? 100 : -1;
  if (size) queueLimit = size / 2;
  lsTrace();
}

Log::~Log() {
  lsTrace();
  finality();
}

void Log::finality() {
  if (!thread_) return;
  if (!thread_->invoke([this]() {
    if (instance_.value == this) LogStream::setCompleted(&LogStream::console_output);
    stopTimer(&timerIdAutosave);
    autoSave = -1;
    AbstractLog::finality();
  }, true)) {
    if (instance_.value == this) LogStream::setCompleted(&LogStream::console_output);
    lsTrace() << "thread not running";
    stopTimer(&timerIdAutosave);
    autoSave = -1;
    AbstractLog::finality();
  }
  AbstractLog::thread_ = Rrd::thread_ = nullptr;
  lsTrace();
}

void Log::output(const Message &m) {
  int i = m.type & 0x07;
  AbstractLog::output(m);
  if (i <= level.load(std::memory_order_relaxed)) {
    Rrd::append(rrdItemFromMessage(m));
    if (!thread_->running()) return;
    if (AbstractThread::current() != thread_) { console_msg("Log", "output executed from different thread, log thread: " + thread_->name() + ", current thread: " + AbstractThread::current()->name()); }
    if (autoSave > 0) {
      autoSave--;
      if (timerIdAutosave >= 0) thread_->modifyTimer(timerIdAutosave, 15000);
      else {
        timerIdAutosave = thread_->appendTimerTask(15000, [this]() {
          stopTimer(&timerIdAutosave);
          if (autoSave < 0) return;
          save();
          autoSave = 100;
        });
      }
    }
  }
}

Rrd::Item Log::rrdItemFromMessage(const Message &m) const {
  DataStream ds;
  ds << m.time << m.type << m.name << m.string << m.note;
  if (!ds.fail()) return ds.array();
  return {};
}

AbstractLog::Message Log::messageFromRrdItem(const Item &_v) const {
  DataStream ds(_v);
  Message m;
  ds >> m.time >> m.type >> m.name >> m.string >> m.note;
  if (!ds.fail()) return m;
  return {};
}

void Log::lsAppend(const Message &m, uint8_t f) {
  Log *_log = instance_.value;
  if (!(f & LOG_STREAM_CONSOLE_ONLY)) {
    _log->append(m);
    if (f & 0x80) {
      if (!_log->thread_->invoke([_log]() {
        _log->flush();
        _log->save();
      }, true)) {
        _log->flush();
        _log->save();
      }
      return;
    }
  } else {
    LogStream::console_output(m, f);
  }
}
