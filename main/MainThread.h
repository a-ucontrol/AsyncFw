/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file MainThread.h @brief The MainThread class. */

#include "../core/Thread.h"
#include "Instance.h"

#ifndef _WIN32
  #define EXIT_ON_UNIX_SIGNAL
#endif

#ifdef USE_QAPPLICATION
  #include <QTimerEvent>
  #include <QSocketNotifier>
  #include <QCoreApplication>
#endif

#ifdef EXIT_ON_UNIX_SIGNAL
  #include <unistd.h>
  #ifdef __linux__
    #define EXIT_EVENTFD
    #include <sys/eventfd.h>
  #else
    #include <fcntl.h>
    #ifndef HAVE_PIPE2
int pipe2(int[2], int);
    #endif
  #endif
#endif

namespace AsyncFw {
/** @class MainThread MainThread.h <AsyncFw/MainThread> @brief A static control interface managing the application's primary execution thread (Main Thread).
@details MainThread initializes the master event loop on the application's boot thread (typically main()). It handles core process-wide shutdown interceptors and manages the primary event loop execution frame.
@par Example
@snippet snippet.dox MainThread */

class MainThread : private Thread
#ifdef USE_QAPPLICATION
    ,
                   private QObject
#endif
{
public:
  /** @brief Sets a custom task to be executed when the main event loop exits. */
  template <typename F>
  static void setExitTask(F function) {
    if (mt_.exitTask && !mt_.invoke([_p = mt_.exitTask]() { delete _p; })) delete mt_.exitTask;
    mt_.exitTask = new Invocable<void()>::Function(std::forward<F>(function));
  }
  /** @brief Starts the master application event loop on the current thread. This call is blocking. @return The application exit status code. */
  static int exec() {
#ifndef USE_QAPPLICATION
    if (mt_.running()) return -1;
    mt_.code_.store(0, std::memory_order_relaxed);
    mt_.Thread::exec();
    return mt_.code_.load(std::memory_order_relaxed);
#else
    {  //lock scope
      LockGuard lock = mt_.lockGuard();
      mt_.state_ = 1;
    }
    if (!qApp) return -1;
    mt_.invoke([]() { mt_.startedEvent(); });
    return qApp->exec();
#endif
  }
  /** @brief Signals the master event loop to terminate gracefully by executing the exit task. This call is safe to use from a UNIX signal handler. */
  static void exit() {
#ifdef EXIT_ON_UNIX_SIGNAL
  /*
  Does not interrupt the current task queue. Producers must stop, and
  long-running tasks must check interruptRequested(), once the queue drains,
  exec() reaches poll() and processes the exit signal.
  */
  #ifdef EXIT_EVENTFD
    if (mt_.eventfd_ >= 0) eventfd_write(mt_.eventfd_, 1);
  #else
    char _c = '\x0';
    if (mt_.exit_pipe[1] >= 0) ::write(mt_.exit_pipe[1], &_c, 1);
  #endif
#else
    mt_.invoke([]() { (*mt_.exitTask)(); });
#endif
  }
  /** @brief Signals the master event loop to terminate gracefully with a specific exit code. @param code The exit code returned by exec(). */
  static void exit(int code) {
    int _v = 0;
    mt_.code_.compare_exchange_strong(_v, code, std::memory_order_relaxed);
    exit();
  }
  /** @brief Initiates an immediate graceful shutdown without executing the exit task. This call is NOT safe to use from a UNIX signal handler. */
  static void quit() {
#ifndef USE_QAPPLICATION
    mt_.Thread::quit();
#else
    qApp->exit(mt_.code_.load(std::memory_order_relaxed));
#endif
  }

private:
  MainThread() : Thread("Main") {
    makeCurrent();
    setExitTask([]() { quit(); });
#ifdef USE_QAPPLICATION
    AbstractThread::current()->invoke([this]() {
      QObject::connect(qApp, &QCoreApplication::aboutToQuit, [this]() {
        finishedEvent();
        {  //lock scope
          LockGuard lock = lockGuard();
          state_ = 2;
        }
        qApp->processEvents();
      });
    });
#endif
#ifdef EXIT_ON_UNIX_SIGNAL
    Thread::current()->started.connect([this]() {
  #ifdef EXIT_EVENTFD
      if (eventfd_ >= 0) return;
      eventfd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
      appendPollTask(eventfd_, AbstractThread::PollIn, [this](AbstractThread::PollEvents) {
        eventfd_t _v;
        if (eventfd_read(eventfd_, &_v) == 0) (*exitTask)();
  #else
      if (exit_pipe[0] >= 0) return;
      pipe2(exit_pipe, O_CLOEXEC | O_NONBLOCK);
      appendPollTask(exit_pipe[0], AbstractThread::PollIn, [this](AbstractThread::PollEvents) {
        char _c;
        if (::read(exit_pipe[0], &_c, sizeof(_c)) == 1) (*exitTask)();
  #endif
      });
    });
#endif
  }
  ~MainThread() {
#ifdef EXIT_ON_UNIX_SIGNAL
  #ifdef EXIT_EVENTFD
    if (eventfd_ >= 0) {
      removePollDescriptor(eventfd_);
      ::close(eventfd_);
    }
  #else
    if (exit_pipe[0] >= 0) {
      removePollDescriptor(exit_pipe[0]);
      ::close(exit_pipe[0]);
      ::close(exit_pipe[1]);
    }
  #endif
#endif
    delete exitTask;
    AbstractInstance::destroyValues();
    doneCurrent();
#ifdef USE_QAPPLICATION
    for (const std::shared_ptr<Poll> &_n : notifiers) { delete _n->task; }
    for (const Timer &_t : timers) { delete _t.task; }
#endif
  }
#ifdef USE_QAPPLICATION
  struct Timer {
    int id;
    int qid;
    AbstractTask *task;
  };
  std::vector<Timer> timers;

  bool running() const override {
    LockGuard lock = lockGuard();
    return state_ == 1;
  }

  virtual int appendTimer(int msec, AbstractTask *task) override {
    int id = 0;
    int qid = -1;
    LockGuard lock = lockGuard();
    std::vector<Timer>::iterator it = timers.begin();
    for (; it != timers.end(); ++it, ++id)
      if (it->id != id) break;
    if (msec > 0) { qid = QObject::startTimer(msec); }
    timers.emplace(it, Timer {id, qid, task});
    return id;
  }

  virtual bool modifyTimer(int id, int msec) override {
    LockGuard lock = lockGuard();
    for (std::vector<Timer>::iterator it = timers.begin(); it != timers.end(); ++it) {
      if (it->id == id) {
        if (it->qid >= 0) QObject::killTimer(it->qid);
        it->qid = (msec > 0) ? QObject::startTimer(msec) : -1;
        return true;
      }
    }
    return false;
  }

  virtual void removeTimer(int id) override {
    AbstractTask *_t = nullptr;
    {  //lock scope
      LockGuard lock = lockGuard();
      for (std::vector<Timer>::iterator it = timers.begin(); it != timers.end(); ++it) {
        if (it->id == id) {
          if (it->qid >= 0) QObject::killTimer(it->qid);
          _t = new Invocable<void()>::Function([p = it->task] { delete p; });
          timers.erase(it);
          break;
        }
      }
    }
    if (!_t) return;
    if (!invokeTask(_t)) {
      (*_t)();
      delete _t;
    }
  }

  void timerEvent(QTimerEvent *e) override {
    int qid = e->timerId();
    AbstractTask *_t = nullptr;
    {  //lock scope
      LockGuard lock = lockGuard();
      for (std::vector<Timer>::iterator it = timers.begin(); it != timers.end(); ++it) {
        if (it->qid == qid) {
          _t = it->task;
          break;
        }
      }
    }
    if (_t) (*_t)();
  }

  bool invokeTask(AbstractTask *task) const override {
    LockGuard lock = lockGuard();
    if (state_ == 2) return false;
    QMetaObject::invokeMethod(const_cast<MainThread *>(this), [task]() {
      (*task)();
      delete task;
    }, Qt::QueuedConnection);
    return true;
  }

  struct Poll {
    Poll(int fd) : in(fd, QSocketNotifier::Read), out(fd, QSocketNotifier::Write) {
      QObject::connect(&in, &QSocketNotifier::activated, [this]() { (*task)(AbstractThread::PollIn); });
      QObject::connect(&out, &QSocketNotifier::activated, [this]() { (*task)(AbstractThread::PollOut); });
    }

    QSocketNotifier in;
    QSocketNotifier out;
    AbstractPollTask *task;
  };

  bool appendPollDescriptor(int fd, AbstractThread::PollEvents e, AbstractPollTask *task) override {
    LockGuard lock = lockGuard();
    for (const std::shared_ptr<Poll> &poll : notifiers)
      if (poll->in.socket() == fd) return false;
    std::shared_ptr<Poll> poll = std::make_shared<Poll>(fd);
    poll->in.setEnabled(e & AbstractThread::PollIn);
    poll->out.setEnabled(e & AbstractThread::PollOut);
    poll->task = task;
    notifiers.append(std::move(poll));
    return true;
  }

  bool modifyPollDescriptor(int fd, PollEvents e) override {
    LockGuard lock = lockGuard();
    for (const std::shared_ptr<Poll> &poll : notifiers)
      if (poll->in.socket() == fd) {
        poll->in.setEnabled(e & AbstractThread::PollIn);
        poll->out.setEnabled(e & AbstractThread::PollOut);
        return true;
      }
    return false;
  }

  void removePollDescriptor(int fd) override {
    AbstractTask *_t = nullptr;
    {  //lock scope
      LockGuard lock = lockGuard();
      for (const std::shared_ptr<Poll> &poll : notifiers)
        if (poll->in.socket() == fd) {
          _t = new Invocable<void()>::Function([p = poll->task] { delete p; });
          notifiers.removeAll(poll);
          break;
        }
    }
    if (!_t) return;
    if (!invokeTask(_t)) {
      (*_t)();
      delete _t;
    }
  }

  QList<std::shared_ptr<Poll>> notifiers;
#endif
  AbstractThread::AbstractTask *exitTask = nullptr;
  std::atomic<int> code_;
#ifdef EXIT_ON_UNIX_SIGNAL
  #ifdef EXIT_EVENTFD
  int eventfd_ = -1;
  #else
  int exit_pipe[2] = {-1, -1};
  #endif
#endif
#ifdef USE_QAPPLICATION
  int state_ = 0;
#endif
  static MainThread mt_;
};
inline MainThread MainThread::mt_;
}  // namespace AsyncFw
