/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file AbstractThread.h @brief The AbstractThread class. */

#include <thread>
#include <mutex>
#include <vector>
#include "LockData.h"
#include "invocable.hpp"

#ifndef _WIN32
  #define POLLIN_ 0x001
  #define POLLPRI_ 0x002
  #define POLLOUT_ 0x004
  #define POLLERR_ 0x008
  #define POLLHUP_ 0x010
  #define POLLNVAL_ 0x020
#else
  #define POLLIN_ 0x0100
  #define POLLPRI_ 0x0400
  #define POLLOUT_ 0x0010
  #define POLLERR_ 0x0001
  #define POLLHUP_ 0x0002
  #define POLLNVAL_ 0x0004
#endif

namespace AsyncFw {
class LogStream;
/** @class AbstractThread AbstractThread.h <AsyncFw/AbstractThread> @brief The AbstractThread class provides the base functionality for thread management.
@details Provides core primitives for thread lifecycle management, naming, and scheduling asynchronous tasks via a task queue. */
class AbstractThread {
  friend class Thread;
  friend LogStream &operator<<(LogStream &, const AbstractThread &);

public:
  /** @enum PollEvents @brief Bitmask constants mirroring system poll definitions (POLLIN, POLLOUT, etc.) for I/O monitoring. */
  enum PollEvents : uint16_t { PollNo = 0, PollIn = POLLIN_, PollPri = POLLPRI_, PollOut = POLLOUT_, PollErr = POLLERR_, PollHup = POLLHUP_ };
  /** @brief The LockGuard type. */
  using LockGuard = std::lock_guard<std::mutex>;
  /** @brief The AbstractTask type. */
  using AbstractTask = Invocable<void()>::Abstract;
  /** @brief The AbstractPollTask type. */
  using AbstractPollTask = Invocable<void(AbstractThread::PollEvents)>::Abstract;

  /** @class Waiter @brief Synchronization primitive for nested event loop.
  @details Spawns a sub-event loop via exec() within the current thread to achieve pseudo-synchronous blocking waits (e.g., inside CoroutineTask::wait()). This keeps the thread processing active events and prevents context deadlocks.
  @note Not thread-safe, complete() must be called on the thread that called wait().
  @warning Cascade Effect (Stack Invariant): Due to the nature of execution nesting, any prior nested exec loop will terminate only after all subsequent (deeper) nested loops are fully completed. */
  class Waiter {
  public:
    /** @brief Signals task completion and initiates a safe exit sequence from the sub-loop. */
    void complete();
    /** @brief Suspends the caller by running a controlled nested exec() loop until completed. */
    void wait();
    /** @brief Returns true if the waiter is currently spinning inside a nested block. */
    bool waiting();

  private:
    AbstractThread *thread_ = nullptr;
  };

  /** @brief Runs a function in a managed thread. @param function The function to be executed. @param sync Blocking wait if true. @return True if the function is added to the queue. */
  template <typename F>
  requires std::is_void_v<std::invoke_result_t<F>> bool invoke(F &&function, bool sync = false) const {
    if (!sync) {
      AbstractTask *_t = new Invocable<void()>::Function<std::decay_t<F>>(std::forward<F>(function));
      if (!invokeTask(_t)) {
        delete _t;
        return false;
      }
      return true;
    }
    if (current() == this) {
      processTasks();
      std::forward<F>(function)();
      return true;
    }
    std::atomic_flag finished;
    AbstractTask *_t = new Invocable<void()>::Function([&function, &finished]() {
      std::forward<F>(function)();
      finished.test_and_set();
      finished.notify_one();
    });
    if (!invokeTask(_t)) {
      delete _t;
      return false;
    }
    for (;;) {
      finished.wait(false);
      if (finished.test()) break;
    }
    return true;
  }
  /** @brief Append poll task. @param fd The file descriptor to poll. @param events Watch events. @param function The poll task function. @return True if the task added. */
  template <typename F>
  bool appendPollTask(int fd, PollEvents events, F &&function) {
    return appendPollDescriptor(fd, events, new Invocable<void(PollEvents)>::Function<std::decay_t<F>>(std::forward<F>(function)));
  }
  /** @brief Append timer task. @param ms Timeout in milliseconds. @param function The timer task function. @return timer id if the task added or value less than zero. */
  template <typename F>
  int appendTimerTask(int ms, F &&function) {
    return appendTimer(ms, new Invocable<void()>::Function<std::decay_t<F>>(std::forward<F>(function)));
  }

  /** @brief Returns a pointer to the AsyncFw::AbstractThread that manages the currently executing thread. */
  static AbstractThread *current();
  /** @brief Returns a synchronized view of all active threads. @return An AbstractThread::Locked structure bundling the thread list reference with its lifetime guard. */
  static LockData<const std::vector<AbstractThread *>> threads();

  /** @brief This is called from the thread when it starts executing. */
  virtual void startedEvent();
  /** @brief This call from the thread when it finishes execution. */
  virtual void finishedEvent();

  /** @brief Returns true if the managed thread is running. */
  virtual bool running() const;
  /** @brief Runs a task in a managed thread. @param task Pointer to AbstractTask. @return True if the task is added to the queue. */
  virtual bool invokeTask(AbstractTask *) const;
  /** @brief Append timer. @param ms timeout in milliseconds. @param task Pointer to AbstractTask. @return timer Id if timer added or value less than zero. */
  virtual int appendTimer(int, AbstractTask *);
  /** @brief Modify timer. @param index The timer index. @param ms Timeout in milliseconds. @return True if the timer modified. */
  virtual bool modifyTimer(int, int);
  /** @brief Remove timer. @param index The timer index. */
  virtual void removeTimer(int);
  /** @brief Append poll descriptor. @param fd The file descriptor to poll. @param events Watch events. @param task Pointer to AbstractPollTask. @return True if the poll descriptor added. */
  virtual bool appendPollDescriptor(int, PollEvents, AbstractPollTask *);
  /** @brief Modify poll descriptor. @param fd The file descriptor to poll. @param events Watch events. @return True if the poll descriptor modified. */
  virtual bool modifyPollDescriptor(int, PollEvents);
  /** @brief Remove poll descriptor. @param fd The file descriptor to poll. */
  virtual void removePollDescriptor(int);

  /** @brief Create a managed thread and run exec(). */
  void start();
  /** @brief Request the interruption of the thread.*/
  void requestInterrupt();
  /** @brief Returns true if an interrupt is requested.*/
  bool interruptRequested() const;
  /** @brief Wait for thread interrupted. This means that requestInterrupt() has been called and all queue tasks have completed. */
  void waitInterrupted() const;
  /** @brief Tells the thread's exec() to exit. */
  void quit();
  /** @brief Wait for the thread's exec() function finished. */
  void waitFinished() const;
  /** @brief Returns the number of tasks in the queue, plus one if there are running task. */
  int workLoad() const;
  /** @brief Returns name of managed thread. */
  std::string name() const;
  /** @brief Locks the managed thread and returns a LockGuard variable. The thread is unblocked after this variable is destroyed. */
  LockGuard lockGuard() const;

protected:
  /** @brief Constructs a thread. @param name Thread name. */
  AbstractThread(const std::string &);
  virtual ~AbstractThread() = 0;

  /** @brief Makes this AbstractThread the current context of the calling thread.
  @details Sets the thread-local pointer returned by current() to this object and changes its state to Started.
  @note Does not acquire the internal mutex. The caller is responsible for synchronizing access to the thread state. */
  void makeCurrent();
  /** @brief Removes this AbstractThread as the current context of the calling thread.
  @details Clears the thread-local pointer returned by current() and changes its state to Finished.
  @note Does not acquire the internal mutex. The caller is responsible for synchronizing access to the thread state. */
  void doneCurrent();
  /** @brief Run manage loop. */
  void exec();
  /** @brief Stop manage loop and wait for finished. */
  void stop();

private:
  void processTasks() const;
  struct Private;
  Private &private_;
};

constexpr AbstractThread::PollEvents operator|(AbstractThread::PollEvents e1, AbstractThread::PollEvents e2) { return static_cast<AbstractThread::PollEvents>(static_cast<uint16_t>(e1) | static_cast<uint16_t>(e2)); }
constexpr bool operator==(AbstractThread::PollEvents, AbstractThread::PollEvents) = delete;
constexpr bool operator!=(AbstractThread::PollEvents, AbstractThread::PollEvents) = delete;
}  // namespace AsyncFw
