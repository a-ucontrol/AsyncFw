/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file Coroutine.h @brief The CoroutineTask, CoroutineAwait, CoroutineInvokeAwait structs. */
/** @example Coroutine/main.cpp Coroutine example @example CoroutineTask/main.cpp CoroutineTask example @example CoroutineDeferredTask/main.cpp CoroutineDeferredTask example @example CoroutineWait/main.cpp CoroutineWait example @example CoroutineInvoke/main.cpp CoroutineInvoke example */

#include <coroutine>
#include <optional>
#include "../core/AnyData.h"
#include "ThreadPool.h"

namespace AsyncFw {
template <typename>
struct CoroutineAwait;
struct CoroutineHandle;

template <typename>
struct CoroutineTask;

/** @struct AbstractCoroutineTask Coroutine.h <AsyncFw/Coroutine> @brief Base class representing a coroutine task that can be suspended and resumed.
@details Manages the C++20 coroutine state, holds the underlying handle, and orchestrates the lifecycle via its internal promise_type. */
struct AbstractCoroutineTask {
  /** @struct promise_type Coroutine.h <AsyncFw/Coroutine> @brief Base promise type object required by the C++20 coroutine standard.
  @details Inherits from UniqueAnyData to allow coroutine state to pass and hold dynamic data types between suspension points and resumption steps. */
  struct promise_type : public UniqueAnyData {
    friend AbstractCoroutineTask;
    promise_type();
    ~promise_type();
    std::suspend_never initial_suspend() noexcept;
    std::suspend_always final_suspend() noexcept;
    void unhandled_exception();
    /** @brief Schedules the coroutine continuation on the thread where the promise_type was created.
    @details Postpones or queues coroutine_handle::resume via the thread event loop.
    @note This guarantees that all subsequent code execution following a co_await split point always resumes safely inside the caller's original thread context. */
    void resume_queued();

  private:
    struct Private;
    Private &private_;
  };
  /** @struct Deferred Coroutine.h <AsyncFw/Coroutine> @brief Move-only wrapper for a coroutine whose invocation is deferred until start(), wait(), or co_await.
  @par Example
  @snippet CoroutineDeferredTask/main.cpp snippet */
  template <typename T = void>
  struct Deferred {
    template <typename F>
    requires(!std::same_as<std::decay_t<F>, Deferred> && std::invocable<std::decay_t<F>> && std::same_as<std::invoke_result_t<std::decay_t<F>>, CoroutineTask<T>>) Deferred(F &&f) : f_(new typename Invocable<CoroutineTask<T>()>::template Function<std::decay_t<F>>(std::decay_t<F>(std::forward<F>(f)))) {}
    Deferred(const Deferred &) = delete;
    Deferred(Deferred &&other) noexcept : f_(other.f_), task_(std::move(other.task_)) {
      other.f_ = nullptr;
      other.task_.reset();
    }
    ~Deferred() {
      task_.reset();
      delete f_;
    }
    Deferred &operator=(const Deferred &) = delete;
    Deferred &operator=(Deferred &&other) noexcept {
      if (this != &other) {
        task_.reset();
        delete f_;
        f_ = other.f_;
        task_ = std::move(other.task_);
        other.f_ = nullptr;
        other.task_.reset();
      }
      return *this;
    }
    /** @brief Starts the coroutine (if needed) and returns its awaitable object. */
    CoroutineAwait<T> operator co_await() {
      start();
      return task_->operator co_await();
    }
    /** @brief Starts the coroutine (if needed) and blocks in a nested event loop until completion. */
    T wait() {
      start();
      return task_->wait();
    }
    /** @brief Returns true if the underlying coroutine has been started. */
    bool started() const noexcept { return task_.has_value(); }
    /** @brief Starts the deferred coroutine if it has not been started yet. */
    void start() {
      if (!task_ && f_) task_.emplace((*f_)());
    }

  private:
    typename Invocable<CoroutineTask<T>()>::Abstract *f_ = nullptr;
    std::optional<CoroutineTask<T>> task_;
  };
  /** @brief Wraps a coroutine callable and its decayed arguments into a Deferred wrapper for later execution. @ingroup coroutine_api */
  template <typename F, typename... Args>
  static auto deferred(F &&f, Args &&...args) {
    using Task = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>;
    using R = typename Task::value_type;
    if constexpr (sizeof...(Args) == 0) {
      return Deferred<R>(std::forward<F>(f));
    } else {
      return Deferred<R>([f = std::forward<F>(f), a = std::make_tuple(std::forward<Args>(args)...)]() mutable -> Task { return std::apply(std::move(f), std::move(a)); });
    }
  }
  /** @brief Wraps a member coroutine function and its decayed arguments into a Deferred wrapper for later execution. @ingroup coroutine_api */
  template <typename M, typename O, typename... Args>
  requires std::is_member_function_pointer_v<M> static auto deferred(M m, O *o, Args &&...args) {
    using Task = std::invoke_result_t<M, O *, std::decay_t<Args>...>;
    using R = typename Task::value_type;
    if constexpr (sizeof...(Args) == 0) {
      return Deferred<R>([m, o]() -> Task { return (o->*m)(); });
    } else {
      return Deferred<R>([m, o, a = std::make_tuple(std::forward<Args>(args)...)]() mutable -> Task { return std::apply([m, o](auto &&...unpacked) -> Task { return (o->*m)(std::forward<decltype(unpacked)>(unpacked)...); }, std::move(a)); });
    }
  }
  ~AbstractCoroutineTask();
  AbstractCoroutineTask(AbstractCoroutineTask &&) noexcept;
  AbstractCoroutineTask &operator=(AbstractCoroutineTask &&) noexcept;
  /** @brief Runs nested exec() and wait for task finished. */
  void wait();

protected:
  AbstractCoroutineTask(promise_type *, std::coroutine_handle<>);
  AbstractCoroutineTask(const AbstractCoroutineTask &) = delete;
  AbstractCoroutineTask &operator=(const AbstractCoroutineTask &) = delete;
  void setContinuation(CoroutineHandle, std::exception_ptr *) const;
  template <typename R>
  CoroutineAwait<R> coAwait() const;
  promise_type *promise;
};

/** @struct CoroutineHandle Coroutine.h <AsyncFw/Coroutine> @brief Type-erased coroutine handle carrying both the raw frame handle and the base promise pointer.*/
struct CoroutineHandle {
  CoroutineHandle(std::coroutine_handle<> h = nullptr) noexcept : handle_(h) {}
  template <typename P>
  requires std::is_base_of_v<AbstractCoroutineTask::promise_type, P> CoroutineHandle(std::coroutine_handle<P> h) noexcept : handle_(h), promise_(&h.promise()) {}
  explicit operator bool() const noexcept { return static_cast<bool>(handle_); }
  bool operator==(const CoroutineHandle &) const noexcept = default;
  void resume() const { handle_.resume(); }
  void destroy() const { handle_.destroy(); }
  AbstractCoroutineTask::promise_type &promise() const noexcept { return *promise_; }
  std::coroutine_handle<> handle() const noexcept { return handle_; }

private:
  std::coroutine_handle<> handle_;
  AbstractCoroutineTask::promise_type *promise_ = nullptr;
};

namespace internal {
template <typename T>
struct CoroutineTaskPromise : AbstractCoroutineTask::promise_type {
  void return_value(T v) { this->setData(std::move(v)); }
};
template <>
struct CoroutineTaskPromise<void> : AbstractCoroutineTask::promise_type {
  void return_void() {}
};
}  // namespace internal

/** @struct CoroutineTask Coroutine.h <AsyncFw/Coroutine> @brief A class representing a coroutine task that can be suspended and resumed, optionally returning a value of type T.
@par Example
@snippet CoroutineTask/main.cpp snippet */
template <typename T = void>
struct CoroutineTask : public AbstractCoroutineTask {
  using value_type = T;
  using Deferred = AbstractCoroutineTask::Deferred<T>;
  using AbstractCoroutineTask::AbstractCoroutineTask;
  using AbstractCoroutineTask::deferred;

  struct promise_type : internal::CoroutineTaskPromise<T> {
    CoroutineTask get_return_object() { return CoroutineTask(this, std::coroutine_handle<promise_type>::from_promise(*this)); }
  };
  T wait() requires(!std::is_void_v<T>) {
    AbstractCoroutineTask::wait();
    return promise->takeData<T>();
  }
  void wait() requires std::is_void_v<T> { AbstractCoroutineTask::wait(); }
  CoroutineAwait<T> operator co_await() const { return coAwait<T>(); }
};

/** @struct CoroutineAwait Coroutine.h <AsyncFw/Coroutine> @brief Generic awaiter for wrapping asynchronous triggers or callback-based APIs into co_await. @tparam R The return type yielded by co_await */
template <typename R = void>
struct CoroutineAwait {
  friend struct AbstractCoroutineTask;
  template <typename T>
  requires std::invocable<const T, CoroutineHandle> CoroutineAwait(T f) : f_(new Invocable<void(const CoroutineHandle)>::Function(std::forward<T>(f))) {}
  CoroutineAwait() = default;
  CoroutineAwait(CoroutineAwait &&) = delete;
  virtual ~CoroutineAwait() {
    if (f_) delete f_;
  }
  void await_suspend(CoroutineHandle h) const noexcept {
    h_ = h;
    if (f_) (*f_)(h);
  }
  bool await_ready() const noexcept { return false; }
  R await_resume() const {
    if (e_) std::rethrow_exception(e_);
    if constexpr (!std::is_void_v<R>) {
      UniqueAnyData &d = p_ ? *p_ : static_cast<UniqueAnyData &>(h_.promise());
      return d.takeData<R>();
    }
  }

private:
  template <typename T>
  requires std::invocable<const T, CoroutineHandle, std::exception_ptr *> CoroutineAwait(AbstractCoroutineTask::promise_type *p, T f) : p_(p), f_(new Invocable<void(const CoroutineHandle)>::Function([f = std::move(f), e = &e_](CoroutineHandle h) { f(h, e); })) {}
  AbstractCoroutineTask::promise_type *p_ = nullptr;
  mutable CoroutineHandle h_;
  mutable std::exception_ptr e_;
  Invocable<void(const CoroutineHandle)>::Abstract *f_ = nullptr;
};

template <typename R>
CoroutineAwait<R> AbstractCoroutineTask::coAwait() const {
  return CoroutineAwait<R>(promise, [this](CoroutineHandle h, std::exception_ptr *e) { setContinuation(h, e); });
}

/** @struct CoroutineInvokeAwait Coroutine.h <AsyncFw/Coroutine> @brief Internal awaiter that moves a specific function call to an event loop or ThreadPool thread. @tparam T Signature matching R(Args...). */
template <typename T>
struct CoroutineInvokeAwait;

template <typename R, typename... Args>
struct [[nodiscard]] CoroutineInvokeAwait<R(Args...)> {
protected:
  template <typename F>
  struct Function final : public Invocable<R(Args...)>::Abstract {
    Function(F &&f) : f_(std::forward<F>(f)) {}
    R operator()(Args... args) override { return f_(std::forward<Args>(args)...); }

  protected:
    F f_;
  };

  template <typename M, typename O>
  struct MemberFunction final : public Invocable<R(Args...)>::Abstract {
    MemberFunction(M m, O *o) : m_(m), o_(o) {}
    R operator()(Args... args) override { return (o_->*m_)(std::forward<Args>(args)...); }

  protected:
    M m_;
    O *o_;
  };

public:
  template <typename F, typename... A>
  CoroutineInvokeAwait(AbstractThread *thread, F &&f, A &&...a) : t_(thread), f_(new Function<F>(std::forward<F>(f))), a_(std::forward<A>(a)...) {}
  template <typename M, typename O, typename... A>
  CoroutineInvokeAwait(AbstractThread *thread, M m, O *o, A &&...a) : t_(thread), f_(new MemberFunction<M, O>(m, o)), a_(std::forward<A>(a)...) {}
  ~CoroutineInvokeAwait() { delete f_; }
  CoroutineInvokeAwait(const CoroutineInvokeAwait &) = delete;
  CoroutineInvokeAwait &operator=(const CoroutineInvokeAwait &) = delete;
  CoroutineInvokeAwait &&operator co_await() && noexcept { return std::forward<CoroutineInvokeAwait>(*this); }
  /*
  Prevent storing the awaitable in an lvalue variable (e.g. auto _a = coInvoke(f, Temp{}); co_await _a;).
  Because _a holds references (Args...), temporary arguments only survive until the end of the
  full-expression containing coInvoke(...).
  */
  CoroutineInvokeAwait &&operator co_await() & = delete;
  void await_suspend(CoroutineHandle h) const noexcept {
    h_ = h;
    ThreadPool::async(t_ ? t_ : ThreadPool::instance()->getThread(), [this]() {
      try {
        if constexpr (std::is_void_v<R>) {
          std::apply(*f_, std::move(a_));
        } else {
          h_.promise().setData(std::apply(*f_, std::move(a_)));
        }
      } catch (...) { e_ = std::current_exception(); }
      h_.promise().resume_queued();
    });
  }
  bool await_ready() const noexcept { return false; }
  R await_resume() const {
    if (e_) std::rethrow_exception(e_);
    if constexpr (!std::is_void_v<R>) return h_.promise().takeData<R>();
  }

private:
  AbstractThread *t_;
  Invocable<R(Args...)>::Abstract *f_;
  mutable CoroutineHandle h_;
  mutable std::tuple<Args...> a_;
  mutable std::exception_ptr e_;
};

/** @defgroup coroutine_api Coroutine API Helpers
@brief Global functions and utilities for seamless C++20 coroutine orchestration.
@{ */
/** @brief Offloads a callable function/lambda to the global ThreadPool and awaits its completion. @param f Free function, lambda, or functor. @param args Arguments to pass into the function. @return An awaitable object yielding the function's return type. */
template <typename F, typename... Args>
auto coInvoke(F &&f, Args &&...args) {
  return CoroutineInvokeAwait<std::invoke_result_t<F, Args...>(Args && ...)>(nullptr, std::forward<F>(f), std::forward<Args>(args)...);
}
/** @brief Offloads a callable function/lambda to a specific Thread loop and awaits its completion. @param t Target AbstractThread pointer. @param f Free function, lambda, or functor. @param args Arguments to pass into the function. @return An awaitable object yielding the function's return type. */
template <typename T = AbstractThread, typename F, typename... Args, typename = std::enable_if_t<std::is_base_of_v<AbstractThread, T>>>
auto coInvoke(T *t, F &&f, Args &&...args) {
  return CoroutineInvokeAwait<std::invoke_result_t<F, Args...>(Args && ...)>(t, std::forward<F>(f), std::forward<Args>(args)...);
}
/** @brief Offloads a class member function to the global ThreadPool and awaits its completion. @param m Member function pointer. @param o Target class object instance. @param args Arguments to pass into the member function. @return An awaitable object yielding the member function's return type. */
template <typename M, typename O, typename... Args>
auto coInvoke(M m, O *o, Args &&...args) {
  return CoroutineInvokeAwait<std::invoke_result_t<M, O, Args...>(Args && ...)>(nullptr, m, o, std::forward<Args>(args)...);
}
/** @brief Offloads a class member function to a specific Thread loop and awaits its completion. @param t Target AbstractThread pointer. @param m Member function pointer. @param o Target class object instance. @param args Arguments to pass into the member function. @return An awaitable object yielding the member function's return type. */
template <typename T = AbstractThread, typename M, typename O, typename... Args>
auto coInvoke(T *t, M m, O *o, Args &&...args) {
  return CoroutineInvokeAwait<std::invoke_result_t<M, O, Args...>(Args && ...)>(t, m, o, std::forward<Args>(args)...);
}
/** @} */
}  // namespace AsyncFw
