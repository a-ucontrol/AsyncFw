/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file ThreadPool.h @brief The AbstractThreadPool and ThreadPool classes. */

#include "../core/Thread.h"
#include "Instance.h"

#define ThreadPool_DEFAULT_WORK_THREADS 1

namespace AsyncFw {
/** @class AbstractThreadPool ThreadPool.h <AsyncFw/ThreadPool> @brief Abstract base class for creating and managing thread pools. */
class AbstractThreadPool {
  friend class ThreadPool;

public:
  /** @class Thread @brief A specialized thread managed by an AbstractThreadPool. */
  class Thread : public AsyncFw::Thread {
    friend class AbstractThreadPool;

  protected:
    /** @brief Gracefully destroys the thread, ensuring all tasks are flushed. */
    virtual void destroy();
    /** @brief Constructs a pool-managed thread. */
    Thread(const std::string &name, AbstractThreadPool *);
    /** @brief Pointer to the parent thread pool that owns this thread. */
    AbstractThreadPool *pool;
  };

  /** @brief Thread-safely returns the list of all active thread pools in the application. */
  static LockData<const std::vector<AbstractThreadPool *>> pools();
  AbstractThreadPool(const std::string &);
  virtual ~AbstractThreadPool() = 0;
  virtual void quit();
  AsyncFw::Thread *thread() { return thread_; }
  /** @brief Returns the identifier name of the thread pool. */
  std::string name() const;
  /** @brief Thread-safely returns the internal list of threads managed by this pool. */
  LockData<const std::vector<AbstractThreadPool::Thread *>> threads();

protected:
  /** @brief Registers a new thread into the pool.
  @warning Caller MUST hold mutex. */
  virtual void appendThread(AbstractThreadPool::Thread *);
  /** @brief Unregisters a thread from the pool.
  @warning Caller MUST hold mutex. */
  virtual void removeThread(AbstractThreadPool::Thread *);
  std::mutex mutex;
  std::vector<AbstractThreadPool::Thread *> threads_;
  AsyncFw::Thread *thread_;

private:
  struct Private;
  Private &private_;
};

/** @class ThreadPool ThreadPool.h <AsyncFw/ThreadPool> @brief Manages a set of reusable worker threads for concurrent task execution, eliminating the need to spawn a new thread for each individual task.
@details By queuing tasks and recycling existing threads, it improves system performance, constrains resource allocation, and significantly reduces the overhead associated with thread creation and destruction.
@snippet ThreadPool/main.cpp snippet */
class ThreadPool : public AbstractThreadPool {
public:
  class Thread : public AbstractThreadPool::Thread {
    friend class ThreadPool;

  public:
    using AbstractThreadPool::Thread::Thread;
    virtual void destroy() override;
  };

  /** @brief Synchronously invokes a function in the given thread's event loop (blocks the caller). */
  template <typename F>
  static bool sync(AbstractThread *_t, F &&f) {
    return _t->invoke(std::forward<F>(f), true);
  }
  /** @brief Asynchronously invokes a function in the given thread's event loop. */
  template <typename F>
  static bool async(AbstractThread *_t, F &&f) {
    return _t->invoke(std::forward<F>(f));
  }
  /** @brief Asynchronously invokes a function in the global/default thread pool. */
  template <typename F>
  static bool async(F &&f) {
    return instance_.value->getThread()->invoke(std::forward<F>(f));
  }
  /** @brief Asynchronously invokes a void function in the target thread, and executes a result callback in the caller's thread upon completion. */
  template <typename F, typename R, typename T = std::invoke_result_t<F>>
  static typename std::enable_if<std::is_void<T>::value, bool>::type async(AbstractThread *thread, F &&function, R &&result) {
    AbstractThread *_t = AbstractThread::current();
    return thread->invoke([_t, function = std::forward<F>(function), result = std::forward<R>(result)]() mutable {
      function();
      _t->invoke([result = std::move(result)]() mutable { result(); });
    });
  }
  /** @brief Asynchronously invokes a non-void function in the target thread, and forwards its return value to a result callback in the caller's thread upon completion. */
  template <typename F, typename R, typename T = std::invoke_result_t<F>>
  static typename std::enable_if<!std::is_void<T>::value, bool>::type async(AbstractThread *thread, F &&function, R &&result) {
    AbstractThread *_t = AbstractThread::current();
    return thread->invoke([_t, function = std::forward<F>(function), result = std::forward<R>(result)]() mutable { _t->invoke([v = function(), result = std::move(result)]() mutable { result(std::move(v)); }); });
  }
  /** @brief Asynchronously invokes a function in the global pool, returning the result to a callback in the caller's thread. */
  template <typename F, typename R>
  static bool async(F &&f, R &&r) {
    return async(instance_.value->getThread(), std::forward<F>(f), std::forward<R>(r));
  }

  /** @brief Returns the instance of the global ThreadPool. */
  static ThreadPool *instance() { return instance_.value; }

  ThreadPool(const std::string &, int = ThreadPool_DEFAULT_WORK_THREADS);
  ThreadPool(int workThreads = ThreadPool_DEFAULT_WORK_THREADS) : ThreadPool("ThreadPool", workThreads) {}
  ~ThreadPool();

  /** @brief Spawns a new named worker thread, optionally running an initializer on the caller's thread before start().
  @details Function f is invoked synchronously on the caller's thread after construction and before start() - the only way to wire started/finished/destroying deterministically (a started.connect() registered after this returns may miss the signal). The framework owns and deletes the wrapper after invocation.
  @param name Thread name. @param f Callable with signature void(Thread *). @return Newly created Thread.
  @note start() runs synchronously, the thread may already be running and may have emitted started() on return. */
  template <typename T, typename = std::enable_if_t<!std::is_convertible_v<T, Invocable<void(Thread *)>::Abstract *>>>
  Thread *createThread(const std::string &name, T f) {
    return createThread(name, new Invocable<void(Thread *)>::Function(std::forward<T>(f)));
  }
  /** @brief Spawns a new worker thread with an empty name, running an initializer on the caller's thread before start().
  @see createThread(const std::string &name, T f) */
  template <typename T, typename = std::enable_if_t<!std::is_convertible_v<T, std::string>>>
  Thread *createThread(T f) {
    return createThread("", new Invocable<void(Thread *)>::Function(std::forward<T>(f)));
  }
  /** @brief Spawns a new named worker thread with no pre-start initializer.
  @details Same lifecycle as the templated overload.
  @param name Thread name. @return Newly created Thread. */
  Thread *createThread(const std::string &name = {}) { return createThread(name, nullptr); }
  /** @brief Selects and returns the least loaded thread from the pool for task distribution.
  @details "Load" is task-queue depth (workLoad()), not CPU usage. If the pool is under max workers size and some worker has an empty queue, it is returned directly - already running, started() long since emitted. Otherwise a new worker is created via createThread(), with its started() timing (started() may fire before or after this returns) and no initializer hook for deterministic pre-start wiring.
  @note Thread-safe, blocks on pool-owner synchronization, and on new-worker startup.
  @return Selected worker, or nullptr if the pool was constructed with workThreads == 0. Callers almost always dereference the result immediately — nullptr means a near-certain crash. Treat workThreads >= 1 as a precondition, not a suggestion. */
  AbstractThreadPool::Thread *getThread();

  void removeThread(AbstractThreadPool::Thread *) override;

private:
  Thread *createThread(const std::string &, Invocable<void(Thread *)>::Abstract *fun);
  AsyncFw_INSTANCE<ThreadPool> instance_;
  std::vector<Thread *> workThreads_;
  int workThreadsSize_;
};
}  // namespace AsyncFw
