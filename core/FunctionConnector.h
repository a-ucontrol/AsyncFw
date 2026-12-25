/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file FunctionConnector.h @brief The AbstractFunctionConnector, FunctionConnector, FunctionConnectorProtected, FunctionConnectionGuard and FunctionConnectionGuardList classes. */
/** @example FunctionConnector/main.cpp FunctionConnector example */

#include <atomic>
#include "AbstractThread.h"

namespace AsyncFw {
class FunctionConnectionGuard;
/** @class AbstractFunctionConnector FunctionConnector.h <AsyncFw/FunctionConnector> @brief The AbstractFunctionConnector class provides the base functionality for FunctionConnector. */
class AbstractFunctionConnector {
  friend FunctionConnectionGuard;

protected:
  struct List;

public:
  class Connection;
  using mutex_t = std::mutex;
  using connection_list_t = std::vector<Connection *>;
  /** @enum ConnectionPolicy @brief Defines the default invocation behavior and validation constraints for the connector.
  @details This enumeration serves two purposes based on the value provided:
  1. **Default Value (Relaxed Modes):** If a subscriber connects without a specific Connection::Type, the connector falls back to the configured ConnectionPolicy (Auto, Direct, Queued, or Sync).
  2. **Strict Constraints (Only Modes):** Values with the Only suffix act as strict compile time validators. */
  enum ConnectionPolicy : uint8_t {
    Auto = 0,           ///< Default is Auto. Any explicit connection types are allowed.
    Direct = 0x01,      ///< Default is Direct. Any explicit connection types are allowed.
    Queued = 0x02,      ///< Default is Queued. Any explicit connection types are allowed.
    Sync = 0x04,        ///< Default is Sync. Any explicit connection types are allowed.
    DirectOnly = 0x11,  ///< Enforces Direct mode. Error if a subscriber explicitly requests type.
    QueuedOnly = 0x12,  ///< Enforces Queued mode. Error if a subscriber explicitly requests type.
    SyncOnly = 0x14     ///< Enforces Sync mode. Error if a subscriber explicitly requests type.
  };
  /** @class Connection FunctionConnector.h <AsyncFw/FunctionConnector> @brief Represents an active linkage between a sender's signal/connector and a specific receiver slot.
  @details The Connection class represents a single active subscription. @n It stores crucial metadata required for dispatching events, including the target execution context AsyncFw::AbstractThread and the requested synchronization strategy Type. @n Instances of this class are typically allocated on the heap when a subscriber calls connect. Lifetime and memory cleanup are managed automatically by the framework, or can be tied to scopes via FunctionConnectionGuard.
  @note The receiver's thread is captured from AbstractThread::current() at construction time, connect() must therefore be called from Thread, from a plain std::thread the captured thread_ is nullptr and Queued/Sync delivery will crash. */
  class Connection {
    friend AbstractFunctionConnector;
    friend FunctionConnectionGuard;

  public:
    /** @enum Type @brief Specifies how a particular receiver slot should be invoked relative to the sender's thread.
    @details Defines the precise execution context and thread synchronization semantics for a specific connection instance during event dispatching. */
    enum Type : uint8_t {
      Auto = AbstractFunctionConnector::Auto,      ///< Evaluates the context at runtime. Uses Direct if AbstractThread::current() matches the receiver's captured thread, otherwise uses Queued.
      Direct = AbstractFunctionConnector::Direct,  ///< Invokes the receiver slot immediately inside the sender's thread. No context switching occurs.
      Queued = AbstractFunctionConnector::Queued,  ///< Posts a task containing a copy of the arguments into the receiver thread's event loop. Execution is asynchronous.
      Sync = AbstractFunctionConnector::Sync,      ///< Dispatches the invocation to the receiver's thread loop, but blocks the sender's thread until execution completes.
      Default = 0x80                               ///< Use the default ConnectionPolicy configuration defined by the connector.
    };
    AbstractThread *thread_;
    Type type_;

  protected:
    Connection(List *, Type);
    virtual ~Connection() = 0;

  private:
    List *list_;
    FunctionConnectionGuard *guard_ = nullptr;
  };
  AbstractFunctionConnector(ConnectionPolicy = Auto);
  AbstractFunctionConnector(AbstractFunctionConnector &&) = delete;

protected:
  struct List : protected connection_list_t {
    using connection_list_t::begin;
    using connection_list_t::empty;
    using connection_list_t::end;
    using connection_list_t::erase;
    using connection_list_t::iterator;
    using connection_list_t::push_back;
    using connection_list_t::size;
    mutex_t mutex;
    std::atomic<int> ref_ {1};
  };
  virtual ~AbstractFunctionConnector() = 0;
  ConnectionPolicy connectionPolicy;
  List *list;
};

namespace internal {
template <AbstractFunctionConnector::ConnectionPolicy P, typename T, typename... Args>
class FunctionConnectorProtected;
template <AbstractFunctionConnector::ConnectionPolicy P = AbstractFunctionConnector::Auto, typename... Args>
class FunctionConnector : public AbstractFunctionConnector {
public:
  FunctionConnector() : AbstractFunctionConnector(P) {}
  template <Connection::Type T = Connection::Default, typename F>
  Connection &connect(F &&f) const {
    if constexpr ((P & 0x10) != 0) { static_assert(T == Connection::Default, "Error: Connection type mismatch!"); }
    constexpr typename Connection::Type type = (T != Connection::Default) ? T : static_cast<Connection::Type>(P & ~0x10);
    std::lock_guard<mutex_t> lock(list->mutex);
#ifndef __clang_analyzer__
    return *new Connection(std::forward<F>(f), list, type != static_cast<Connection::Type>(0x80) ? type : static_cast<Connection::Type>(connectionPolicy & ~0x10));
#endif
  }
  template <Connection::Type T = Connection::Default, typename M, typename O>
  Connection &connect(M m, O *o) const {
    if constexpr ((P & 0x10) != 0) { static_assert(T == Connection::Default, "Error: Connection type mismatch!"); }
    constexpr typename Connection::Type type = (T != Connection::Default) ? T : static_cast<Connection::Type>(P & ~0x10);
    std::lock_guard<mutex_t> lock(list->mutex);
#ifndef __clang_analyzer__
    return *new Connection(m, o, list, type != static_cast<Connection::Type>(0x80) ? type : static_cast<Connection::Type>(connectionPolicy & ~0x10));
#endif
  }
  template <typename... A>
  requires(std::constructible_from<Args, A> && ...) void operator()(A &&...args) const {
    send([]<typename T>(T &&a) -> decltype(auto) {
      if constexpr (std::convertible_to<T &, Args &>) return std::forward<T>(a);
      else return static_cast<std::decay_t<Args>>(std::forward<T>(a));
    }(std::forward<A>(args))...);
  }
  void operator()(const Args &...args) const { send(static_cast<Args>(args)...); }

protected:
  struct AbstractFunction : Invocable<void(Args &...)>::Abstract {
    std::atomic_int ref_ {1};
  };
  struct Tuple {
    template <typename... A>
    Tuple(A &&...args) : data(std::forward<A>(args)...) {}
    std::tuple<std::decay_t<Args>...> data;
    std::atomic_int ref_ {1};
  };
  struct QueuedTask : public AbstractThread::AbstractTask {
  public:
    QueuedTask(AbstractFunction *f, Tuple *t) : f_(f), t_(t) { t->ref_.fetch_add(1, std::memory_order_relaxed); }
    ~QueuedTask() {
      if (f_->ref_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete f_;
      if (t_->ref_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete t_;
    }
    void operator()() override { std::apply(*f_, t_->data); }
    AbstractFunction *f_;
    Tuple *t_;
  };

  class Connection : public AbstractFunctionConnector::Connection {
    friend FunctionConnector;

  public:
    template <typename F>
    Connection(F &&f, List *l, Type t) : AbstractFunctionConnector::Connection(l, t), f_(new Function<std::decay_t<F>>(std::forward<F>(f))) {}
    template <typename M, typename O>
    Connection(M m, O *o, List *l, Type t) : AbstractFunctionConnector::Connection(l, t), f_(new MemberFunction<M, O>(m, o)) {}

  private:
    template <typename F>
    struct Function final : AbstractFunction {
      template <typename T>
      Function(T &&f) : f_(std::forward<T>(f)) {}
      void operator()(Args &...args) override { this->f_(args...); }
      F f_;
    };
    template <typename M, typename O>
    struct MemberFunction final : AbstractFunction {
      MemberFunction(M m, O *o) : m_(m), o_(o) {}
      void operator()(Args &...args) override { (this->o_->*this->m_)(args...); }
      M m_;
      O *o_;
    };
    ~Connection() override {
      if (f_->ref_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete f_;
    }
    AbstractFunction *f_;
  };

private:
  template <typename... A>
  void send(A &&...args) const {
    struct Invoke {
      AbstractThread *thread;
      AbstractFunction *f;
      AbstractFunctionConnector::Connection::Type t;
    };
    std::vector<Invoke> _il;
    Tuple *_args = nullptr;
    {  //lock scope
      std::lock_guard<mutex_t> lock(list->mutex);
      if (list->empty()) return;
      _il.reserve(list->size());
      for (const AbstractFunctionConnector::Connection *c : *list) {
        static_cast<const Connection *>(c)->f_->ref_.fetch_add(1, std::memory_order_relaxed);
        _il.push_back({static_cast<const Connection *>(c)->thread_, static_cast<const Connection *>(c)->f_, static_cast<const Connection *>(c)->type_});
      }
    }
    for (const Invoke &i : _il) {
      if (i.t == Connection::Direct || (i.t != Connection::Queued && AbstractThread::current() == i.thread)) {
        if (!_args) (*i.f)(args...);
        else std::apply(*i.f, _args->data);
        if (i.f->ref_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete i.f;
        continue;
      }
      if (i.t != Connection::Sync) {
        if (!_args) _args = new Tuple(std::forward<A>(args)...);
        AbstractThread::AbstractTask *_t = new QueuedTask(i.f, _args);
        if (!i.thread->invokeTask(_t)) delete _t;
        continue;
      }
      if (!_args) i.thread->invoke([_f = i.f, &args...]() { (*_f)(args...); }, true);
      else i.thread->invoke([_f = i.f, _args]() { std::apply(*_f, _args->data); }, true);
      if (i.f->ref_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete i.f;
    }
    if (_args && _args->ref_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete _args;
  }
};
// A protected connector where only a single designated sender can emit messages.
template <AbstractFunctionConnector::ConnectionPolicy P, typename T, typename... Args>
class FunctionConnectorProtected : private FunctionConnector<P, Args...> {
  friend T;

public:
  using FunctionConnector<P, Args...>::connect;

protected:
  using FunctionConnector<P, Args...>::operator();
};
}  // namespace internal

/** @class FunctionConnector FunctionConnector.h <AsyncFw/FunctionConnector> @brief Provides a thread-safe, publisher-subscriber mechanism to establish sender-to-receivers connections.
@details Receivers can be automatically invoked in their own designated target threads (the default behavior). Other frameworks typically implement this asynchronous communication pattern using bare callbacks or function pointers. @n FunctionConnector messages (signals) are generated by an object when its internal state changes in a way that might be of interest to other application components. While these connectors are public functions and can technically be emitted from anywhere, it is highly recommended to emit them exclusively from within the class that defines them. @n To strictly restrict message emission to only one specific object type and enforce encapsulation, use the FunctionConnector::Protected variant instead.
@par The class supports three declaration variants depending on encapsulation and validation needs:
1. **Basic Variant (Auto policy):** @code AsyncFw::FunctionConnector<int, std::string> connector; @endcode
2. **Protected Variant (Auto policy, emission restricted to Sender):** @code AsyncFw::FunctionConnector<int, std::string>::Protected<Sender> connector; @endcode
3. **Strict Compile-Time Variant (Emission restricted to Sender and strict connection type validation):** @code AsyncFw::FunctionConnector<int, std::string>::Policy<AsyncFw::AbstractFunctionConnector::DirectOnly>::Protected<Sender> connector; @endcode
@note All subscription registrations and signal emissions are fully synchronized internally.
@par Example
@snippet FunctionConnector/main.cpp snippet */
template <typename... Args>
class FunctionConnector : public internal::FunctionConnector<AbstractFunctionConnector::Auto, Args...> {
public:
#ifdef __AsyncFw_DOC__  // for doxygen
  /** @brief Establishes a connection to a callable target.
  @details Allows registering lambdas, static functions, and functors. @n If the connector has a strict policy (like DirectOnly), requesting an incompatible type at compile time will trigger a static_assert error.
  @note **Usage styles:**
  @code
  // Style 1: Use default policy configuration
  sender->connector.connect(lambda);
  // Style 2: Explicitly enforce connection behavior via template argument
  sender->connector.connect<AsyncFw::AbstractFunctionConnector::Connection::Queued>(lambda);
  @endcode
  @tparam T The thread execution context strategy. @param f The callable target object representing the receiver slot. @return Reference to the managed Connection. */
  template <AbstractFunctionConnector::Connection::Type T = AbstractFunctionConnector::Connection::Default, typename F>
  AbstractFunctionConnector::Connection &connect(F &&f) const;

  /** @brief Connects a specific class member method.
  @note **Usage styles:**
  @code
  // Style 1: Use default policy configuration
  sender->connector.connect(&MethodConnectionExample::method, &object);
  // Style 2: Explicitly enforce connection behavior via template argument
  sender->connector.connect<Connection::Direct>(&MethodConnectionExample::method, &object);
  @endcode
  @tparam T The thread execution context strategy. @param m The pointer to the member function of the target object. @param o The pointer to the specific instance of the object containing the member function. @return Reference to the managed Connection. */
  template <AbstractFunctionConnector::Connection::Type T = AbstractFunctionConnector::Connection::Default, typename M, typename O>
  AbstractFunctionConnector::Connection &connect(M m, O *o) const;

  /** @brief Emits/Sends the signal, notifying all connected receivers.
  @details Iterates through the delivery list and dispatches arguments to each slot based on their configured Connection::Type. Supports forwarding, implicit conversions, and braced-init-lists for Args.
  @param args The pack of arguments to forward to all subscribed receivers. */
  template <typename... A>
  void operator()(A &&...args) const;
#endif
  /** @brief A protected connector variant where only a single designated owner class can emit messages.
  @details Enhances encapsulation by preventing external code from triggering the connector. External code can only subscribe to notifications. Uses the default ConnectionPolicy::Auto.
  @tparam T The owner class (emitter) that is granted exclusive access to message emission. */
  template <typename T>
  using Protected = internal::FunctionConnectorProtected<AbstractFunctionConnector::Auto, T, Args...>;
  /** @struct Policy @brief A configuration interface to enforce a specific connection policy at compile time.
  @tparam P The enforced strict policy (e.g., Direct, QueuedOnly, etc.). */
  template <AbstractFunctionConnector::ConnectionPolicy P>
  struct Policy : internal::FunctionConnector<P, Args...> {
    template <typename T>
    using Protected = internal::FunctionConnectorProtected<P, T, Args...>;
#ifdef __AsyncFw_DOC__  // for doxygen
    /** @copydoc FunctionConnector::connect(F &&f) const */
    template <AbstractFunctionConnector::Connection::Type T = AbstractFunctionConnector::Connection::Default, typename F>
    AbstractFunctionConnector::Connection &connect(F &&f) const;
    /** @copydoc FunctionConnector::connect(M m, O *o) const */
    template <AbstractFunctionConnector::Connection::Type T = AbstractFunctionConnector::Connection::Default, typename M, typename O>
    AbstractFunctionConnector::Connection &connect(M m, O *o) const;
    /** @copydoc FunctionConnector::operator()(A &&...args) const */
    template <typename... A>
    void operator()(A &&...args) const;
#endif
  };
};

/** @class FunctionConnectionGuard FunctionConnector.h <AsyncFw/FunctionConnector> @brief An RAII guard that automatically manages the lifecycle of a FunctionConnector connection.
@details This class provides automated connection management using the Resource Acquisition Is Initialization (RAII) idiom. When a FunctionConnectionGuard goes out of scope or is destroyed, it automatically disconnects and cleans up its associated connection. It supports move semantics, allowing the guard to be transferred between scopes or stored inside containers. It explicitly disables copying.
@warning **This class is NOT thread-safe.** It must be owned by exactly one thread and manipulated (constructed, moved, assigned, destroyed) from that thread only, unless external synchronization is applied. @par Multiple threads may call connect() / emit concurrently while a guard on another thread is being destroyed. Guard destruction is the only mutating operation that is protected.
@note A guard is optional, connections owned by the connector are cleaned up automatically when the connector is destroyed. Attach a guard only when the subscriber must disconnect earlier than the connector (e.g., the subscriber's scope ends first).
@par Example
@snippet snippet.dox FunctionConnectorGuard */
class FunctionConnectionGuard {
  friend AbstractFunctionConnector;

public:
  /** @brief Constructs an empty, uninitialized connection guard. */
  FunctionConnectionGuard();
  /** @brief Move constructor. Transfers connection ownership from another guard */
  FunctionConnectionGuard(FunctionConnectionGuard &&) noexcept;
  /** @brief Constructs a guard and binds it to an active connection. @param connection Reference to the connection to be managed. */
  FunctionConnectionGuard(AbstractFunctionConnector::Connection &);
  /** @brief Destructor. Automatically triggers disconnection and frees connection resources. */
  ~FunctionConnectionGuard();
  /** @brief Assigns a new active connection to this guard. Disconnects previously managed connection. @param connection Reference to the new connection. */
  void operator=(AbstractFunctionConnector::Connection &);
  /** @brief Move assignment operator. Safely releases current connection and takes ownership of another. @param guard Rvalue reference to the source guard. */
  FunctionConnectionGuard &operator=(FunctionConnectionGuard &&) & noexcept;
  /** @brief Checks if the guard is currently managing an active connection. @return True If managing an active connection. */
  operator bool() const { return connection_; }

private:
  AbstractFunctionConnector::Connection *connection_;
  AbstractFunctionConnector::List *list_;
  void destroyConnection();
};

/** @class FunctionConnectionGuardList FunctionConnector.h <AsyncFw/FunctionConnector> @brief A helper container designed to manage multiple FunctionConnectionGuard lifecycles at once.
@details Inherits from std::vector<FunctionConnectionGuard>. It provides a convenient way to aggregate multiple connection guards within a single scope (e.g., inside a controller or view class). When the list goes out of scope, all registered connections are safely and automatically disconnected.
@par Example
@snippet snippet.dox FunctionConnectorGuardList */
class FunctionConnectionGuardList : public std::vector<FunctionConnectionGuard> {
public:
  /** @brief Appends a moving connection guard to the management list. */
  void operator+=(FunctionConnectionGuard &&);
};
}  // namespace AsyncFw
