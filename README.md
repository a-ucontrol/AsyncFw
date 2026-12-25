# AsyncFw

Async Framework is a self-contained C++23 runtime for asynchronous programming. It provides timers, poll notifiers, thread-safe signals/slots, asynchronous sockets, and native C++23 coroutines on top of a custom event loop, so long-running work can be offloaded to worker threads without blocking the main loop.

See the [GitHub repository], [documentation], and [examples] for details.

[GitHub repository]: https://github.com/a-ucontrol/AsyncFw
[documentation]: https://a-ucontrol.github.io/AsyncFw
[examples]: https://a-ucontrol.github.io/AsyncFw/examples.html

---

## Core Architecture & Components

### 1. The Core Backbone: `AbstractThread`

`AbstractThread` is the base of the framework. It is a `std::thread` wrapper with its own **task queue** and **event loop**.

* **Reactor loop**: `AbstractThread::exec()` runs a polling loop. The backend is selected at build time:
  * **`io_uring`** when `ENABLE_IO_URING` is defined (`io_uring_wait_cqe_timeout`),
  * **`epoll`** on Linux (`epoll_wait`, optionally edge-triggered via `EPOLL_EDGE_TRIGGERED`),
  * **`poll()`** elsewhere (including `WSAPoll` on Windows).
* **Inter-thread wakeup**: when another thread posts a task via `invoke()`, the task is added to a synchronized queue and the target thread's blocking wait is interrupted. The wake mechanism is build-time selectable: `eventfd` on Linux, `pipe2` on generic POSIX, a loopback UDP socket pair on Windows, or a self-close socket in the debug configuration.
* **Nested exec()**: `exec()` may be re-entered. The framework tracks the nesting level, drains pending tasks first, and yields to timers/poll events instead of blocking.
* **Graceful shutdown**: `requestInterrupt()` and `waitInterrupted()` move the thread through a defined state sequence (`WaitStarted → Running → WaitInterrupted → Interrupted → WaitFinished → Finished`), ensuring queued work is flushed before resources are released.

### 2. Cross-Thread Signals: `FunctionConnector`

`FunctionConnector` is a thread-safe signal/slot mechanism. The `Protected` variant restricts signal emission to the owning class, while any external component can connect using a `const` reference.

Connection policies are chosen per subscriber:

| Policy | Behaviour |
|---|---|
| `Direct` | Runs in the emitting thread. |
| `Queued` | Posts a task to the receiver's thread event loop. |
| `Sync` | Posts to the receiver's thread and blocks the emitter until done. |
| `Auto` (default) | `Direct` if emitter and receiver share a thread, `Queued` otherwise. |
| `DirectOnly` / `QueuedOnly` / `SyncOnly` | Enforces the corresponding mode via `FunctionConnector::Policy<...>` and triggers a `static_assert` if a subscriber requests a different `Connection::Type`. |

```cpp
#include <string>
#include <AsyncFw/FunctionConnector>
#include <AsyncFw/MainThread>
#include <AsyncFw/Thread>
#include <AsyncFw/Timer>
#include <AsyncFw/LogStream>

class MethodConnectionExample {
public:
  void method(int val, const std::string &str) { lsNotice() << val << str; }
};

class Sender {
public:
  Sender() {
    timer.timeout.connect([this]() {
      AsyncFw::AbstractThread *ct = AsyncFw::AbstractThread::current();
      logInfo() << cnt << "send from thread:" << ct->name() << ct;
      connector(++cnt, "");
      if (cnt == 10) {
        timer.stop();
        AsyncFw::MainThread::exit(0);
      }
    });
    timer.start(10);
  }
  AsyncFw::FunctionConnector<int, const std::string &>::Protected<Sender> connector;
private:
  int cnt = 0;
  AsyncFw::Timer timer;
};

class Receiver {
public:
  Receiver(const std::string &name, const Sender &sender) {
    fcg = sender.connector.connect([name_ = name](int val, const std::string &) {
      AsyncFw::AbstractThread *ct = AsyncFw::AbstractThread::current();
      logInfo() << name_ << "received" << val << "run in thread" << ct->name() << ct;
    });
  }
  AsyncFw::FunctionConnectionGuard fcg;
};

int main(int, char **) {
  AsyncFw::Thread thread("SenderThread");
  thread.start();

  Sender *sender = nullptr;
  thread.invoke([&sender]() { sender = new Sender(); }, true);
  if (!sender) {
    lsError() << "Sender creation failed";
    return 1;
  }

  Receiver receiver1("R1", *sender);
  Receiver receiver2("R2", *sender);

  MethodConnectionExample _e;
  sender->connector.connect(&MethodConnectionExample::method, &_e);

  auto lambda = [](int val, const std::string &) {
    lsNotice() << "sender->connector (lambda)" << val;
  };
  sender->connector.connect(lambda);

  logNotice() << "Start Application";
  int ret = AsyncFw::MainThread::exec();

  // Destroy the Sender on the thread that owns it.
  thread.invoke([&sender]() { delete sender; sender = nullptr; }, true);
  return ret;
}
```

### 3. Coroutines and Cross-Thread Dispatch: `coInvoke`

The coroutine layer (`CoroutineTask`, `CoroutineAwait`, `CoroutineInvokeAwait`) ties C++23 coroutines into the cross-thread infrastructure.

* **Suspension and thread marshalling**: `CoroutineAwait` suspends a coroutine until an asynchronous callback resumes its handle (such as `Timer::coTimeout()`), while `CoroutineInvokeAwait` (via `coInvoke`) dispatches a callable to a target thread or thread pool. When the work completes, `promise_type::resume_queued()` schedules the continuation back onto the thread where the coroutine was created.
* **State transport**: the `promise_type` inherits from `UniqueAnyData`, so a background task can store its result (including move-only types such as `std::unique_ptr`) in the coroutine frame and `await_resume` can retrieve it via `takeData()`.
* **Deferred execution**: `CoroutineTask<T>::Deferred` (created via `CoroutineTask<>::deferred(...)`) wraps a coroutine callable and its decayed arguments without starting execution until `start()`, `co_await`, or `wait()` is called, allowing lazy or batch-scheduled launches and type-erased storage in `UniqueAny`.
* **`coInvoke`**: awaitable helper for calling free functions, lambdas, or member methods and getting the return value back. Without an explicit target thread the call is scheduled onto the global `ThreadPool` instance, which must have been created during bootstrap.

```cpp
#include <AsyncFw/MainThread>
#include <AsyncFw/ThreadPool>
#include <AsyncFw/Coroutine>
#include <AsyncFw/LogStream>

int heavyCalculation(int input) {
  return input * 42;
}

AsyncFw::CoroutineTask<> runApplicationLogic() {
  lsNotice() << "Starting application flow on Main thread...";
  int computationResult = co_await AsyncFw::coInvoke(heavyCalculation, 10);
  lsNotice() << "Computation returned:" << computationResult;
  AsyncFw::MainThread::exit(0);
}

int main(int, char **) {
  // coInvoke() without an explicit target thread uses the global ThreadPool,
  // which must exist before the first co_await.
  AsyncFw::Instance<AsyncFw::ThreadPool>::create("CoroutineExamplePool");

  runApplicationLogic();  // fire-and-forget; MainThread::exit() ends exec()
  logNotice() << "Booting Main Engine Event Loop...";
  return AsyncFw::MainThread::exec();
}
```

Waiting on a timer:

```cpp
#include <chrono>
#include <AsyncFw/MainThread>
#include <AsyncFw/Timer>
#include <AsyncFw/LogStream>

AsyncFw::CoroutineTask<> task(AsyncFw::Timer *timer) {
  lsDebug() << "coro task" << std::chrono::system_clock::now();
  co_await timer->coTimeout(10);
  lsDebug() << "coro task" << std::chrono::system_clock::now();
  co_await timer->coTimeout(10);
  lsDebug() << "coro task" << std::chrono::system_clock::now();
  AsyncFw::MainThread::exit(0);
}

int main(int, char **) {
  AsyncFw::Timer timer1;
  timer1.start(10);
  AsyncFw::Timer timer2;

  timer1.timeout.connect([]() { lsDebug() << std::chrono::system_clock::now() << " timer1 timeout"; });
  timer2.timeout.connect([]() { lsDebug() << std::chrono::system_clock::now() << " timer2 timeout"; });

  task(&timer2);

  logNotice() << "Start Application";
  int ret = AsyncFw::MainThread::exec();
  return ret;
}
```

### 4. Network Worker Thread: `Thread` and Sockets

`Thread` derives from `AbstractThread` and specializes in managing network connections (`AbstractSocket`, `AbstractTlsSocket`, `DataArraySocket`).

* **Socket ownership**: `Thread` owns the sockets registered on it. On destruction it stops its loop, waits for it to finish, and closes/deletes every remaining socket.
* **`SIGPIPE` blocking**: on POSIX systems, `Thread::startedEvent()` blocks `SIGPIPE` via `pthread_sigmask` so a remote disconnect during a TLS handshake does not terminate the process.
* **TLS layer**: `AbstractTlsSocket` overrides read/write paths to `SSL_read`/`SSL_write` (supporting both direct socket descriptors and OpenSSL `BIO` pairs) and drives the non-blocking handshake state machine (`SSL_accept`/`SSL_connect`).

### 5. TLS Configuration: `TlsContext`

`TlsContext` wraps `SSL_CTX` and separates TLS configuration from network I/O.

* **Reference-counted lifetime**: `TlsContext` is copy-only (move operations are deleted); the underlying OpenSSL context is shared across copies and released once the last copy is destroyed.
* **PKI helpers**: `generateKey` supports RSA (`EVP_RSA_gen`), ECDSA curves (e.g., `prime256v1`, `secp384r1`), and EdDSA (`ED25519`, `ED448`); `generateCertificate`, `generateRequest` (CSR), and `signRequest` (X.509 signing) handle certificate issuance; `appendTrusted` and `setDefaultVerifyPaths` configure the trust store.
* **Peer verification**: `setVerifyPeer`, `setVerifyName` (hostname / SAN / IP check), and `setIgnoreErrors` (`IgnoreErrors::TimeValidity`) control validation during the handshake.
* **Immutability**: the class is not thread-safe for modification. Configure it fully before assigning it to a socket.

### 6. Task Distribution: `ThreadPool`

`ThreadPool` manages a set of reusable worker threads.

* **Load balancing**: `getThread()` returns the least-loaded worker, creating new workers lazily up to `workThreadsSize`.
* **Callback round-trip**: `ThreadPool::async(thread, fn, result)` runs `fn` on the worker and invokes `result` back on the caller's thread with the return value (or with no argument for `void` returns).

### 7. Logging: `LogStream`

`LogStream` is a thread-safe diagnostic stream with RAII lifetime.

* **RAII flush**: a temporary `LogStream` instance accumulates output and flushes when the statement ends. Concurrent output is serialized via `std::osyncstream`.
* **Two interfaces**: C++ stream insertion (`operator<<`) and `std::format`-style `output("value: {}", v)`.
* **Level macros**: `lsTrace`/`lsDebug`/... macros can be compiled out via `LS_NO_*` defines; `logTrace`/`logDebug`/... are always compiled in.

### 8. Application Master: `MainThread`

`MainThread` privately inherits from `Thread` and exposes a static control interface for the primary application event loop.

* **`MainThread::exec()`**: starts the event loop on the current thread. `MainThread::exit()` and `MainThread::exit(code)` request graceful shutdown (running the configured exit task) from any thread or, when `EXIT_ON_UNIX_SIGNAL` is active, from a POSIX signal handler via a self-pipe / `eventfd`. `MainThread::quit()` exits immediately without running the exit task and is not signal-safe.
* **Qt integration (`USE_QAPPLICATION`)**: `MainThread::exec()` delegates to `qApp->exec()`. Framework primitives are mapped to Qt equivalents — timers via `QObject::startTimer`, queued tasks via `QMetaObject::invokeMethod`, and descriptor readiness via `QSocketNotifier`.

### 9. mDNS / DNS-SD: `MulticastDns`

`MulticastDns` implements mDNS and DNS-SD over the framework's event loop.

* **Event-loop integration**: descriptor readiness for mDNS sockets is registered with the owning `AbstractThread`, so no extra thread is required.
* **Multiple instances**: each `MulticastDns` instance owns its own sockets and buffers, so different instances can browse or publish independent service types concurrently.
* **Thread safety**: the internal host list is guarded by a `std::mutex`; sockets and buffers are released on destruction.
* **Signals**: `hostAdded`, `hostChanged`, and `hostRemoved` are `FunctionConnector`s. A goodbye packet (TTL=0) is reported through `hostChanged` with `port == 0`; removal (expiry or `stopQuerier()`) is reported through `hostRemoved`.

### 10. HTTP & WebSocket: `HttpServer` and `HttpSocket`

`HttpSocket` and `HttpServer` provide asynchronous HTTP/1.1 and RFC 6455 WebSocket communication over `AbstractTlsSocket`.

* **HTTP/1.1 framing**: supports `Content-Length` bodies, `Transfer-Encoding: chunked`, persistent keep-alive connections, and chunked static file streaming (`HttpSocket::sendFile()`) with upload progress reporting.
* **Routing & middleware**: `HttpServer::addRoute()` matches exact URIs and `<arg>` path segments, generates automatic CORS `OPTIONS` responses when enabled, and evaluates a global `setPeek()` interceptor hook before dispatching handlers.
* **WebSocket upgrade**: `HttpServer::Request::switchingProtocols()` and `HttpSocket::webSocketUpgrade()` perform the HTTP `101 Switching Protocols` handshake and transition the socket to text/binary WebSocket frame I/O (`webSocketSend()`, `webSocketReceived`, `sendToWebSockets()`).

### 11. Multi-Threaded Framed TCP: `DataArrayTcpServer` and `DataArrayTcpClient`

`DataArrayTcpServer` and `DataArrayTcpClient` build on `AbstractThreadPool` and `DataArraySocket` to manage pools of length-prefixed binary packet connections.

* **Worker pool distribution**: incoming and outgoing `DataArraySocket` instances are distributed across worker threads up to `maxThreads`, with per-socket read/write buffer limits, idle timeouts, keep-alive probes, and automatic reconnection (`DataArrayTcpClient`).
* **Selective TLS**: TLS encryption can be enabled globally via `setTlsContext()` and exempted per host address via `setEncryptionDisabled()`.
* **Safe cross-thread inspection**: `sockets(visitor)` runs the visitor on each worker's own thread to inspect live sockets without data races.

### 12. Stale-While-Revalidate Cache: `Cache<T>`

`Cache<T>` is a thread-safe TTL cache implementing the Stale-While-Revalidate pattern.

* **Non-blocking readers**: `acquire<Mode::Lock::Shared>()` returns a `LockData` guard over a `std::shared_mutex`, allowing concurrent readers to access the cached value without blocking each other.
* **Single-winner refresh**: when the TTL expires (or `refresh()` is called), the first caller atomically claims the update slot and emits `update()`, while concurrent readers continue receiving the stale value until `touch()` or `store()` commits the refreshed state.
