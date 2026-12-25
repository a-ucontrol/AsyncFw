// Tests for classes under main/.
// Groups:
//   A. ThreadPool          — destroy thread from its own task.
//   B. Coroutine           — suspend/resume, wait, coInvoke (basic).
//   C. FileSystemWatcher   — shared dir watch, file lifecycle, delete+recreate.
//   D. Coroutine — TST     — coInvoke copy/move semantics for value types.
//
// Threading layout:
//   - ThreadPool lives on a dedicated `poolOwner` thread so that its
//     internal sync-invokes (from workers back to the pool owner) are
//     served while the main thread is blocked in wait_for().
//   - Coroutine tests spin up their own AsyncFw::Thread, so resume_queued
//     has a live event loop to land in.
//   - FileSystemWatcher runs on MainThread::exec() and must run last: the
//     first MainThread::exit() permanently finishes Main's event loop, and
//     any later invokeTask() would silently return false.
//

#include <condition_variable>
#include <set>
#include <unordered_map>
#ifndef _WIN32
  #include <pthread.h>
  #include <signal.h>
  #include <dirent.h>
#endif

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <AsyncFw/ThreadPool>
#include <AsyncFw/Coroutine>
#include <AsyncFw/Thread>
#include <AsyncFw/Timer>
#include <AsyncFw/MainThread>
#include <AsyncFw/FileSystemWatcher>
#include <AsyncFw/File>
#include <AsyncFw/Rrd>
#include <AsyncFw/LogStream>
#include <AsyncFw/Log>
#include <AsyncFw/HttpServer>
#include <AsyncFw/ListenSocket>
#include <AsyncFw/DataArrayTcpClient>
#include <AsyncFw/MulticastDns>

static_assert(!std::is_copy_constructible_v<AsyncFw::CoroutineAwait<void>>);
static_assert(!std::is_move_constructible_v<AsyncFw::CoroutineAwait<void>>);
static_assert(!std::is_copy_assignable_v<AsyncFw::CoroutineAwait<void>>);
static_assert(!std::is_move_assignable_v<AsyncFw::CoroutineAwait<void>>);
static_assert(!std::is_copy_constructible_v<AsyncFw::CoroutineInvokeAwait<void()>>);
static_assert(!std::is_move_constructible_v<AsyncFw::CoroutineInvokeAwait<void()>>);
static_assert(!std::is_copy_assignable_v<AsyncFw::CoroutineInvokeAwait<void()>>);
static_assert(!std::is_move_assignable_v<AsyncFw::CoroutineInvokeAwait<void()>>);
static_assert(requires(AsyncFw::CoroutineInvokeAwait<void(void)> &&a) { std::move(a).operator co_await(); });
template <typename T>
concept HasLvalueCoAwait = requires(T &a) { a.operator co_await(); };
static_assert(!HasLvalueCoAwait<AsyncFw::CoroutineInvokeAwait<void()>>);
using namespace AsyncFw;
using Conn = AbstractFunctionConnector::Connection;

namespace {

void log_output(const LogStream::Message &message, uint8_t flags) {
  if ((message.type & 0x07) > 5) return;
  LogStream::console_output(message, flags);
}

// ============================================================================
// Test harness
// ============================================================================

std::atomic<int> g_failed {0};
std::atomic<int> g_total {0};

#define EXPECT(cond)                                                                        \
  do {                                                                                      \
    ++g_total;                                                                              \
    if (!(cond)) {                                                                          \
      ++g_failed;                                                                           \
      lsError() << LogStream::Color::Red << "FAIL" << __FILE__ << ':' << __LINE__ << #cond; \
    }                                                                                       \
  } while (0)

#define EXPECT_MSG(cond, msg)                                                                                 \
  do {                                                                                                        \
    ++g_total;                                                                                                \
    if (!(cond)) {                                                                                            \
      ++g_failed;                                                                                             \
      lsError() << LogStream::Color::Red << "FAIL" << __FILE__ << ':' << __LINE__ << #cond << " — " << (msg); \
    }                                                                                                         \
  } while (0)

template <typename F>
bool wait_for(F pred, int ms = 2000) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return pred();
}

#ifndef _WIN32
int open_fd_count() {
  int n = 0;
  DIR *d = opendir("/proc/self/fd");
  if (!d) return -1;
  while (struct dirent *e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    ++n;
  }
  closedir(d);
  return n;
}

// ============================================================================
// Group G. MainThread re-exec
// ============================================================================
//
// Moved here from core.cpp: exercises MainThread::exec()/exit(int), not core
// primitives. Verifies that repeated exec() cycles do not leak fds and
// return the code passed to exit(int). Must run BEFORE Group F (exit-signal),
// which leaves mt_.eventfd_ with pending writes and would short-circuit the
// next exec() on the first poll without firing the timer. Independent of
// FileSystemWatcher (Group C): both exit via MainThread::exit() and leave no
// pending eventfd writes behind.
void test_mainthread_reexec() {
  std::atomic<int> started_count {0};
  std::atomic<int> finished_count {0};
  FunctionConnectionGuardList guards;
  guards += FunctionConnectionGuard(Thread::current()->started.connect<Conn::Direct>([&]() { ++started_count; }));
  guards += FunctionConnectionGuard(Thread::current()->finished.connect<Conn::Direct>([&]() { ++finished_count; }));

  int fds_before = open_fd_count();

  {
    bool timer_fired = false;
    Timer::single(10, [&timer_fired]() {
      timer_fired = true;
      MainThread::exit(0);
    });
    int r1 = MainThread::exec();
    EXPECT(r1 == 0);
    EXPECT(timer_fired);
  }
  int fds_after_1 = open_fd_count();

  {
    bool timer_fired = false;
    Timer::single(10, [&timer_fired]() {
      timer_fired = true;
      MainThread::exit(42);
    });
    int r2 = MainThread::exec();
    EXPECT(r2 == 42);
    EXPECT(timer_fired);
  }
  int fds_after_2 = open_fd_count();

  lsNotice() << "started:" << started_count.load() << "finished:" << finished_count.load();
  lsNotice() << "fds: before=" << fds_before << "after 1st=" << fds_after_1 << "after 2nd=" << fds_after_2;

  EXPECT(fds_after_1 == fds_before + 1);
  EXPECT(fds_after_2 == fds_after_1);
}
#endif  // !_WIN32

// ---------------------------------------------------------------------------
// TST — probe object for copy/move semantics verification (mirrors core.cpp).
// Kept independent from core.cpp because test binaries are separate; sharing
// would require a common header, which is deliberately avoided.
// ---------------------------------------------------------------------------
struct TST {
  static std::atomic<int> copies_;
  static std::atomic<int> moves_;
  static std::atomic<int> live_;

  int val = 0;

  explicit TST(int v = 0) : val(v) {
    ++live_;
    lsDebug() << "ctor" << val;
  }
  TST(const TST &o) : val(o.val) {
    ++live_;
    ++copies_;
    lsDebug() << "copy" << val;
  }
  TST(TST &&o) noexcept : val(o.val) {
    o.val = -1;  // moved-from marker
    ++live_;
    ++moves_;
    lsDebug() << "move" << val;
  }
  TST &operator=(const TST &o) {
    val = o.val;
    ++copies_;
    lsDebug() << "copy=" << val;
    return *this;
  }
  TST &operator=(TST &&o) noexcept {
    if (this != &o) {
      val = o.val;
      o.val = -1;
      ++moves_;
      lsDebug() << "move=" << val;
    }
    return *this;
  }
  ~TST() {
    --live_;
    lsDebug() << "dtor" << val;
  }
};
inline bool isMovedFrom(const TST &t) { return t.val == -1; }

std::atomic<int> TST::copies_ {0};
std::atomic<int> TST::moves_ {0};
std::atomic<int> TST::live_ {0};

struct TSTMeter {
  int copies;
  int moves;
  int live;
  TSTMeter() : copies(TST::copies_.load()), moves(TST::moves_.load()), live(TST::live_.load()) {}
  int copiesDelta() const { return TST::copies_.load() - copies; }
  int movesDelta() const { return TST::moves_.load() - moves; }
  int liveDelta() const { return TST::live_.load() - live; }
};

// ============================================================================
// Group A. ThreadPool
// ============================================================================

// Thread::destroy() must be safe to call from within a task running on that
// same thread. Internally destroy() sync-invokes back to the pool's owning
// thread, so the pool must live on a separate AsyncFw::Thread whose exec()
// is running while the main thread waits here.
//
// Note: createThread() already schedules start() in the pool owner thread;
// calling start() again from here would log "thread already running".
void test_threadpool_destroy_from_own_task() {
  ThreadPool *pool = ThreadPool::instance();
  EXPECT(pool != nullptr);

  std::atomic<bool> reachedEnd {false};

  ThreadPool::Thread *t = pool->createThread("DestroyFromOwnTask");
  t->invoke([t, &reachedEnd]() {
    t->destroy();
    // Must not touch t after destroy() — it may already be scheduled for
    // deletion by the pool's owner thread.
    reachedEnd = true;
  });

  EXPECT(wait_for([&] { return reachedEnd.load(); }));
  EXPECT(wait_for([&] { return pool->threads()->empty(); }));
}

// ============================================================================
// Group A'. ThreadPool getThread() with Log on the pool owner
// ============================================================================
//
// Regression: getThread() deadlocked when Log lived on the same thread as
// the pool's owner.
//
// Two sub-scenarios must both complete:
//   1) getThread from the owner itself (original repro from the user)
//   2) getThread from a foreign thread (same root cause)
//
// Detected via wait_for(..., 3000). On timeout we cannot recover (the caller
// is stuck in getThread), so we force-exit with a clear message instead of
// hanging the CI run.
void test_threadpool_getthread_with_log_on_owner() {
  // Dedicated owner thread — do not disturb the global pool.
  Thread owner("getthread-log-owner");
  owner.start();

  // Log and a fresh ThreadPool live on `owner` — Log.thread_ == pool.thread_.
  ThreadPool *pool = nullptr;
  owner.invoke([&]() {
    Instance<Log>::create(0);  // in-memory, no file
    pool = new ThreadPool("GetThreadLogPool", 1);
  }, true);

  // --- Sub-scenario 1: getThread from the owner ---------------------------
  std::atomic<AbstractThread *> fromOwner {nullptr};
  std::atomic<bool> doneOwner {false};
  owner.invoke([&]() {
    fromOwner = pool->getThread();
    doneOwner = true;
  });
  if (!wait_for([&] { return doneOwner.load(); }, 3000)) {
    lsError() << "getThread() from owner did not return within 3s "
                 "(deadlock regression: getThread must use pool::mutex, "
                 "not owner's private_.mutex)";
    std::_Exit(1);
  }
  EXPECT(fromOwner.load() != nullptr);

  // --- Sub-scenario 2: getThread from a foreign thread --------------------
  std::atomic<AbstractThread *> fromForeign {nullptr};
  std::atomic<bool> doneForeign {false};
  Thread caller("getthread-caller");
  caller.start();
  caller.invoke([&]() {
    fromForeign = pool->getThread();
    doneForeign = true;
  });
  if (!wait_for([&] { return doneForeign.load(); }, 3000)) {
    lsError() << "getThread() from foreign thread did not return within 3s "
                 "(deadlock regression)";
    std::_Exit(1);
  }
  EXPECT(fromForeign.load() != nullptr);

  // --- Cleanup ------------------------------------------------------------
  // Barrier caller first so it is idle before touching pool/Log.
  caller.invoke([]() {}, true);

  // Order matters: destroy Log first, so ~Log::finality sets
  // LogStream::setCompleted(&console_output). Then pool teardown logs
  // (from the queued thread-destroy tasks) route straight to console and
  // never re-enter Log::append while we hold any mutex.
  owner.invoke([&]() { Instance<Log>::destroy(); }, true);

  owner.invoke([&]() {
    delete pool;  // queues thread-destroy tasks on owner
  }, true);
  owner.invoke([]() {}, true);  // drain

  // ~owner runs here; its exec() is idle because everything above drained.
}

struct PoolWorkerStats {
  std::atomic<int> active {0};
  std::atomic<int> maxActive {0};
  std::atomic<int> completed {0};
};

void update_max_atomic(std::atomic<int> &target, int value) {
  int old = target.load(std::memory_order_relaxed);
  while (old < value && !target.compare_exchange_weak(old, value, std::memory_order_relaxed)) {}
}
// Concurrent getThread() + invoke() from foreign producers:
// verifies worker creation up to limit, per-worker callback serialization,
// and exact once execution of all accepted tasks.
void test_threadpool_concurrent_getthread_and_invoke() {
  lsNotice() << "=== ThreadPool concurrent getThread() + invoke() ===";

  constexpr int kMaxWorkers = 4;
  constexpr int kProducers = 8;
  constexpr int kTasksPerProducer = 128;
  constexpr int kExpectedTasks = kProducers * kTasksPerProducer;

  Thread owner("main-pool-concurrent-owner");
  owner.start();

  ThreadPool *pool = nullptr;
  owner.invoke([&]() { pool = new ThreadPool("MainConcurrentPool", kMaxWorkers); }, true);
  EXPECT(pool != nullptr);
  if (!pool) return;

  std::mutex statsMutex;
  std::unordered_map<AbstractThreadPool::Thread *, std::shared_ptr<PoolWorkerStats>> statsByWorker;
  std::atomic<int> ready {0};
  std::atomic<bool> start {false};
  std::atomic<int> accepted {0};
  std::atomic<int> completed {0};
  std::atomic<int> nullWorkers {0};
  std::atomic<int> rejectedTasks {0};
  std::atomic<int> wrongThread {0};
  std::vector<std::unique_ptr<std::atomic<int>>> taskRuns;
  taskRuns.reserve(kExpectedTasks);
  for (int i = 0; i < kExpectedTasks; ++i) taskRuns.push_back(std::make_unique<std::atomic<int>>(0));

  std::vector<std::thread> producers;
  producers.reserve(kProducers);
  for (int p = 0; p < kProducers; ++p) {
    producers.emplace_back([&, p]() {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();

      for (int i = 0; i < kTasksPerProducer; ++i) {
        const int taskId = p * kTasksPerProducer + i;
        AbstractThreadPool::Thread *worker = pool->getThread();
        if (!worker) {
          nullWorkers.fetch_add(1, std::memory_order_relaxed);
          continue;
        }

        std::shared_ptr<PoolWorkerStats> stats;
        {
          std::lock_guard<std::mutex> lock(statsMutex);
          auto [it, inserted] = statsByWorker.try_emplace(worker);
          if (inserted) it->second = std::make_shared<PoolWorkerStats>();
          stats = it->second;
        }

        const bool queued = worker->invoke([&, worker, stats, taskId]() {
          if (AbstractThread::current() != worker) wrongThread.fetch_add(1, std::memory_order_relaxed);
          taskRuns[taskId]->fetch_add(1, std::memory_order_relaxed);

          const int active = stats->active.fetch_add(1, std::memory_order_acq_rel) + 1;
          update_max_atomic(stats->maxActive, active);

          std::this_thread::sleep_for(std::chrono::microseconds(100));

          stats->active.fetch_sub(1, std::memory_order_acq_rel);
          stats->completed.fetch_add(1, std::memory_order_relaxed);
          completed.fetch_add(1, std::memory_order_release);
        });

        if (queued) accepted.fetch_add(1, std::memory_order_relaxed);
        else rejectedTasks.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  EXPECT_MSG(wait_for([&]() { return ready.load(std::memory_order_acquire) == kProducers; }, 10000), "producer threads did not reach the start gate");
  start.store(true, std::memory_order_release);

  for (std::thread &producer : producers) producer.join();

  EXPECT_MSG(wait_for([&]() { return completed.load(std::memory_order_acquire) == accepted.load(std::memory_order_relaxed); }, 10000), "accepted ThreadPool tasks did not all complete");
  EXPECT(nullWorkers.load() == 0);
  EXPECT(rejectedTasks.load() == 0);
  EXPECT(accepted.load() == kExpectedTasks);
  EXPECT(completed.load() == accepted.load());
  EXPECT(wrongThread.load() == 0);

  int missingOrDuplicate = 0;
  for (const auto &runs : taskRuns) {
    if (runs->load(std::memory_order_relaxed) != 1) ++missingOrDuplicate;
  }
  EXPECT(missingOrDuplicate == 0);

  int workerCount = 0;
  {
    auto workers = pool->threads();
    workerCount = static_cast<int>(workers->size());
  }

  int observedWorkers = 0;
  int serializedWorkers = 0;
  int workerCompleted = 0;
  {
    std::lock_guard<std::mutex> lock(statsMutex);
    observedWorkers = static_cast<int>(statsByWorker.size());
    for (const auto &[worker, stats] : statsByWorker) {
      (void)worker;
      workerCompleted += stats->completed.load(std::memory_order_relaxed);
      if (stats->maxActive.load(std::memory_order_relaxed) == 1) ++serializedWorkers;
    }
  }

  EXPECT(workerCount >= 1);
  EXPECT(workerCount <= kMaxWorkers);
  EXPECT(observedWorkers == workerCount);
  EXPECT(serializedWorkers == observedWorkers);
  EXPECT(workerCompleted == accepted.load());

  owner.invoke([&]() {
    delete pool;
    pool = nullptr;
  }, true);
  EXPECT(pool == nullptr);
}

// ThreadPool destruction drains tasks already accepted into the worker queue
// and blocks until the active task and all queued tasks finish.
void test_threadpool_quit_drains_accepted_tasks() {
  lsNotice() << "=== ThreadPool quit() drains accepted tasks ===";

  constexpr int kQueuedTasks = 128;

  Thread owner("main-pool-drain-owner");
  owner.start();

  ThreadPool *pool = nullptr;
  owner.invoke([&]() { pool = new ThreadPool("MainDrainPool", 1); }, true);
  EXPECT(pool != nullptr);
  if (!pool) return;

  AbstractThreadPool::Thread *worker = pool->getThread();
  EXPECT(worker != nullptr);
  if (!worker) {
    owner.invoke([&]() {
      delete pool;
      pool = nullptr;
    }, true);
    return;
  }

  std::atomic<bool> blockerStarted {false};
  std::atomic<bool> blockerSawQuit {false};
  std::atomic<int> drained {0};
  std::atomic<int> wrongThread {0};
  std::atomic<int> lateCallbacks {0};
  std::atomic<bool> poolDestroyed {false};
  std::vector<std::unique_ptr<std::atomic<int>>> taskRuns;
  taskRuns.reserve(kQueuedTasks);
  for (int i = 0; i < kQueuedTasks; ++i) taskRuns.push_back(std::make_unique<std::atomic<int>>(0));

  const bool blockerQueued = worker->invoke([&]() {
    blockerStarted.store(true, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
      if (AbstractThread::current()->interruptRequested()) {
        blockerSawQuit.store(true, std::memory_order_release);
        break;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  });
  EXPECT(blockerQueued);
  EXPECT_MSG(wait_for([&]() { return blockerStarted.load(std::memory_order_acquire); }, 10000), "blocking task did not start");

  int accepted = 0;
  for (int i = 0; i < kQueuedTasks; ++i) {
    const bool queued = worker->invoke([&, worker, i]() {
      if (AbstractThread::current() != worker) wrongThread.fetch_add(1, std::memory_order_relaxed);
      if (poolDestroyed.load(std::memory_order_acquire)) lateCallbacks.fetch_add(1, std::memory_order_relaxed);
      taskRuns[i]->fetch_add(1, std::memory_order_relaxed);
      drained.fetch_add(1, std::memory_order_release);
    });
    if (queued) ++accepted;
  }
  EXPECT(accepted == kQueuedTasks);

  owner.invoke([&]() {
    delete pool;
    pool = nullptr;
  }, true);
  poolDestroyed.store(true, std::memory_order_release);

  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  EXPECT(pool == nullptr);
  EXPECT(blockerSawQuit.load(std::memory_order_acquire));
  EXPECT(drained.load(std::memory_order_acquire) == accepted);

  int missingOrDuplicate = 0;
  for (const auto &runs : taskRuns) {
    if (runs->load(std::memory_order_relaxed) != 1) ++missingOrDuplicate;
  }
  EXPECT(missingOrDuplicate == 0);
  EXPECT(wrongThread.load() == 0);
  EXPECT(lateCallbacks.load() == 0);
}

// Concurrent submission attempts with a serialized shutdown boundary
// when a foreign thread calls ThreadPool::quit().
void test_threadpool_shutdown_with_concurrent_submission() {
  lsNotice() << "=== ThreadPool concurrent submissions + foreign quit() ===";

  constexpr int kProducers = 4;
  constexpr int kTasksPerProducer = 32;
  constexpr int kMaxWorkers = 1;
  constexpr int kTaskCapacity = kProducers * kTasksPerProducer;

  Thread owner("main-pool-submit-owner");
  owner.start();

  ThreadPool *pool = nullptr;
  owner.invoke([&]() { pool = new ThreadPool("MainSubmitPool", kMaxWorkers); }, true);
  EXPECT(pool != nullptr);
  if (!pool) return;

  AbstractThreadPool::Thread *worker = pool->getThread();
  EXPECT(worker != nullptr);
  if (!worker) {
    owner.invoke([&]() {
      delete pool;
      pool = nullptr;
    }, true);
    return;
  }

  std::mutex blockerMutex;
  std::condition_variable blockerCv;
  bool releaseBlocker = false;
  std::atomic<bool> blockerStarted {false};
  const bool blockerQueued = worker->invoke([&]() {
    blockerStarted.store(true, std::memory_order_release);
    std::unique_lock<std::mutex> lock(blockerMutex);
    blockerCv.notify_all();
    blockerCv.wait(lock, [&]() { return releaseBlocker; });
  });
  EXPECT(blockerQueued);
  EXPECT_MSG(wait_for([&]() { return blockerStarted.load(std::memory_order_acquire); }, 10000), "worker blocker did not start");

  std::vector<std::unique_ptr<std::atomic<int>>> acceptedFlags;
  std::vector<std::unique_ptr<std::atomic<int>>> taskRuns;
  acceptedFlags.reserve(kTaskCapacity);
  taskRuns.reserve(kTaskCapacity);
  for (int i = 0; i < kTaskCapacity; ++i) {
    acceptedFlags.push_back(std::make_unique<std::atomic<int>>(0));
    taskRuns.push_back(std::make_unique<std::atomic<int>>(0));
  }

  std::mutex admissionMutex;
  bool accepting = true;
  std::atomic<int> ready {0};
  std::atomic<bool> start {false};
  std::atomic<int> readyForShutdown {0};
  std::atomic<bool> allowPostCloseAttempt {false};
  std::atomic<int> closedSubmissions {0};
  std::atomic<int> unexpectedLateAccess {0};
  std::atomic<int> accepted {0};
  std::atomic<int> rejected {0};
  std::atomic<int> completed {0};
  std::atomic<int> wrongThread {0};
  std::vector<std::thread> producers;
  producers.reserve(kProducers);

  for (int p = 0; p < kProducers; ++p) {
    producers.emplace_back([&, p]() {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();

      for (int i = 0; i < kTasksPerProducer; ++i) {
        const int taskId = p * kTasksPerProducer + i;
        std::lock_guard<std::mutex> admission(admissionMutex);
        if (!accepting) {
          rejected.fetch_add(1, std::memory_order_relaxed);
          break;
        }

        AbstractThreadPool::Thread *selected = pool->getThread();
        if (!selected) {
          rejected.fetch_add(1, std::memory_order_relaxed);
          continue;
        }

        const bool queued = selected->invoke([&, selected, taskId]() {
          if (AbstractThread::current() != selected) wrongThread.fetch_add(1, std::memory_order_relaxed);
          taskRuns[taskId]->fetch_add(1, std::memory_order_relaxed);
          completed.fetch_add(1, std::memory_order_release);
        });

        if (queued) {
          acceptedFlags[taskId]->store(1, std::memory_order_release);
          accepted.fetch_add(1, std::memory_order_relaxed);
        } else {
          rejected.fetch_add(1, std::memory_order_relaxed);
        }
      }

      readyForShutdown.fetch_add(1, std::memory_order_release);
      while (!allowPostCloseAttempt.load(std::memory_order_acquire)) std::this_thread::yield();
      {
        std::lock_guard<std::mutex> admission(admissionMutex);
        if (accepting) unexpectedLateAccess.fetch_add(1, std::memory_order_relaxed);
        else closedSubmissions.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  EXPECT_MSG(wait_for([&]() { return ready.load(std::memory_order_acquire) == kProducers; }, 10000), "submission producers did not reach the start gate");
  start.store(true, std::memory_order_release);

  EXPECT_MSG(wait_for([&]() { return readyForShutdown.load(std::memory_order_acquire) == kProducers; }, 10000), "producers did not finish their pre-shutdown batches");
  EXPECT(accepted.load() == kTaskCapacity);
  EXPECT(rejected.load() == 0);

  std::atomic<bool> quitEntered {false};
  std::atomic<bool> quitReturned {false};
  std::thread quitter([&]() {
    std::unique_lock<std::mutex> admission(admissionMutex);
    accepting = false;
    quitEntered.store(true, std::memory_order_release);
    pool->quit();
    quitReturned.store(true, std::memory_order_release);
  });

  EXPECT_MSG(wait_for([&]() { return quitEntered.load(std::memory_order_acquire); }, 10000), "foreign thread did not enter pool quit()");
  EXPECT_MSG(wait_for([&]() { return worker->interruptRequested(); }, 10000), "quit() did not request worker shutdown");
  allowPostCloseAttempt.store(true, std::memory_order_release);

  {
    std::lock_guard<std::mutex> lock(blockerMutex);
    releaseBlocker = true;
  }
  blockerCv.notify_all();

  if (!wait_for([&]() { return quitReturned.load(std::memory_order_acquire); }, 10000)) {
    lsError() << "foreign ThreadPool::quit() did not return after releasing the worker blocker";
    std::_Exit(1);
  }
  quitter.join();
  for (std::thread &producer : producers) producer.join();

  EXPECT(accepted.load() == kTaskCapacity);
  EXPECT(rejected.load() == 0);
  EXPECT(closedSubmissions.load() == kProducers);
  EXPECT(unexpectedLateAccess.load() == 0);
  EXPECT(completed.load() == accepted.load());
  EXPECT(wrongThread.load() == 0);

  int mismatches = 0;
  for (int i = 0; i < kTaskCapacity; ++i) {
    const int expected = acceptedFlags[i]->load(std::memory_order_acquire);
    const int actual = taskRuns[i]->load(std::memory_order_relaxed);
    if (actual != expected) ++mismatches;
  }
  EXPECT_MSG(mismatches == 0, "accepted tasks must execute exactly once; rejected tasks must not execute");

  {
    auto workers = pool->threads();
    EXPECT(workers->empty());
  }
  owner.invoke([&]() {
    delete pool;
    pool = nullptr;
  }, true);
  EXPECT(pool == nullptr);
}

// Repeated pool creation/destruction verifies workLoad() accounting
// across busy workers and leaves no registry leaks.
void test_threadpool_repeated_create_destroy() {
  lsNotice() << "=== ThreadPool repeated create/destroy ===";

  constexpr int kIterations = 24;
  constexpr int kWorkersPerPool = 3;

  Thread owner("main-pool-cycle-owner");
  owner.start();

  size_t baselineThreads = 0;
  {
    auto threads = AbstractThread::threads();
    baselineThreads = threads->size();
  }
  size_t baselinePools = 0;
  {
    auto pools = AbstractThreadPool::pools();
    baselinePools = pools->size();
  }

  for (int iteration = 0; iteration < kIterations; ++iteration) {
    ThreadPool *pool = nullptr;
    owner.invoke([&]() { pool = new ThreadPool("MainCyclePool-" + std::to_string(iteration), kWorkersPerPool); }, true);

    EXPECT(pool != nullptr);
    if (!pool) continue;

    std::mutex blockerMutex;
    std::condition_variable blockerCv;
    bool releaseAll = false;
    std::atomic<int> started {0};
    std::atomic<int> completed {0};
    std::atomic<int> wrongThread {0};
    int rejected = 0;

    std::vector<std::unique_ptr<std::atomic<int>>> runs;
    runs.reserve(kWorkersPerPool);
    for (int i = 0; i < kWorkersPerPool; ++i) runs.push_back(std::make_unique<std::atomic<int>>(0));

    for (int i = 0; i < kWorkersPerPool; ++i) {
      AbstractThreadPool::Thread *worker = pool->getThread();
      if (!worker) {
        ++rejected;
        continue;
      }
      const bool queued = worker->invoke([&, worker, i]() {
        if (AbstractThread::current() != worker) wrongThread.fetch_add(1, std::memory_order_relaxed);
        runs[i]->fetch_add(1, std::memory_order_relaxed);
        started.fetch_add(1, std::memory_order_release);
        std::unique_lock<std::mutex> lock(blockerMutex);
        blockerCv.notify_all();
        blockerCv.wait(lock, [&]() { return releaseAll; });
        completed.fetch_add(1, std::memory_order_release);
      });
      if (!queued) ++rejected;
    }

    EXPECT_MSG(wait_for([&]() { return started.load(std::memory_order_acquire) == kWorkersPerPool; }, 3000), "getThread() did not start a distinct busy worker in iteration " + std::to_string(iteration));

    {
      auto activeWorkers = pool->threads();
      EXPECT_MSG(activeWorkers->size() == kWorkersPerPool, "pool worker registry size mismatch in iteration " + std::to_string(iteration));
    }

    {
      std::lock_guard<std::mutex> lock(blockerMutex);
      releaseAll = true;
    }
    blockerCv.notify_all();

    EXPECT_MSG(wait_for([&]() { return completed.load(std::memory_order_acquire) == kWorkersPerPool; }, 10000), "pool worker task did not complete in iteration " + std::to_string(iteration));
    EXPECT(rejected == 0);
    EXPECT(wrongThread.load() == 0);
    for (const auto &run : runs) EXPECT(run->load(std::memory_order_relaxed) == 1);

    owner.invoke([&]() {
      delete pool;
      pool = nullptr;
    }, true);
    EXPECT(pool == nullptr);

    size_t threadCount = 0;
    {
      auto threads = AbstractThread::threads();
      threadCount = threads->size();
    }
    size_t poolCount = 0;
    {
      auto pools = AbstractThreadPool::pools();
      poolCount = pools->size();
    }
    EXPECT_MSG(threadCount == baselineThreads, "managed thread registry did not return to baseline in iteration " + std::to_string(iteration));
    EXPECT_MSG(poolCount == baselinePools, "thread-pool registry did not return to baseline in iteration " + std::to_string(iteration));
  }
}

// ============================================================================
// Group B. Coroutine — basics
// ============================================================================

// Basic co_await with synchronous resume: control returns to the caller
// frame and the coroutine body completes without any external event source.
void test_coroutine_basic_suspend_resume() {
  std::atomic<int> steps {0};

  auto coro = [&]() -> CoroutineTask<> {
    ++steps;
    co_await CoroutineAwait<void>([](CoroutineHandle h) {
      h.resume();  // resume immediately, still inside await_suspend
    });
    ++steps;
  };

  coro();
  EXPECT(steps.load() == 2);
}

// CoroutineTask::wait() must block until return_void() has run.
// The coroutine is created inside `t`, so Timer::single lands on `t` and
// its nested exec (spawned by CoroutineTask::wait) serves the resume.
void test_coroutine_wait_blocks_until_done() {
  Thread t("coro-wait");
  t.start();

  std::atomic<bool> completed {false};
  std::atomic<bool> waitReturned {false};

  t.invoke([&]() {
    auto coro = [&]() -> CoroutineTask<> {
      co_await CoroutineAwait<void>([](CoroutineHandle h) { Timer::single(20, [h]() { h.resume(); }); });
      completed = true;
    };
    CoroutineTask ct = coro();
    ct.wait();
    waitReturned = true;
  }, true);

  EXPECT(completed.load());
  EXPECT(waitReturned.load());
}

// coInvoke must return the callable's value back through co_await.
// The coroutine is created and awaited inside its own thread so that
// resume_queued has a live event loop to post the continuation into.
void test_coroutine_coInvoke_returns_value() {
  Thread t("coro-invoke-val");
  t.start();

  std::atomic<int> result {0};
  std::atomic<bool> finished {false};

  t.invoke([&]() {
    auto coro = [&]() -> CoroutineTask<> {
      int r = co_await coInvoke([]() -> int { return 42; });
      result = r;
      finished = true;
    };
    coro().wait();
  });

  EXPECT(wait_for([&] { return finished.load(); }));
  EXPECT(result.load() == 42);
}

// coInvoke must handle void-returning callables.
void test_coroutine_coInvoke_void() {
  Thread t("coro-invoke-void");
  t.start();

  std::atomic<bool> ranCallable {false};
  std::atomic<bool> finished {false};

  t.invoke([&]() {
    auto coro = [&]() -> CoroutineTask<> {
      co_await coInvoke([&]() { ranCallable = true; });
      finished = true;
    };
    coro().wait();
  });

  EXPECT(wait_for([&] { return finished.load(); }));
  EXPECT(ranCallable.load());
}

#if !defined(_WIN32) || defined(USE_QAPPLICATION)
// ============================================================================
// Group C'. FileSystemWatcher — IN_CLOSE_WRITE bypasses debounce (characterization)
// ============================================================================
//
// Contract being pinned here (verified against linux/FileSystemWatcher.cpp):
//
//   IN_MODIFY / IN_ATTRIB  → append_()  → we_[]        → debounce(1000ms) → Changed
//   IN_CLOSE_WRITE         → notify(Changed) IMMEDIATELY + remove_(w)     → Changed
//
// So a single write() produces TWO inotify events on the watched file
// (IN_MODIFY and then IN_CLOSE_WRITE), and IN_CLOSE_WRITE emits Changed
// right away while cancelling the pending debounce for that Watch*.
//
// Consequences pinned by this test:
//
//   1. Two separate write() calls -> two Changed notifications, NOT one.
//      The debounce window does not coalesce across close-write boundaries.
//
//   2. Recreating the Watch* between the two write() calls (removePath +
//      addPath) does NOT produce a duplicate Changed. removePath() calls
//      remove_(w), which cancels any pending debounce entry for the old
//      Watch*, and addPath() allocates a fresh Watch* whose subsequent
//      IN_CLOSE_WRITE fires exactly once. If a regression ever introduced
//      a dangling entry in we_[] (pointer-vs-key comparison bug), the
//      debounce timer would notify a freed Watch* and either crash under
//      ASan or emit an extra Changed here.
//
//   3. The debounce timer itself fires with an empty we_[] because both
//      IN_MODIFY entries were cancelled by their matching IN_CLOSE_WRITE.
//      It must not emit anything at that point.
void test_filesystemwatcher_recreate_in_debounce_window() {
  const std::string dir = "/tmp/AsyncFw-test-FileSystemWatcher-recreate";
  const std::string f = dir + "/recreate.txt";

  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  // Create the file first so addPath() takes the "file exists" branch
  // (file watch). The directory-watch path is a different state machine
  // and is already covered by test_filesystemwatcher_scenarios().
  {
    File _f {f};
    _f.open(std::ios::binary | std::ios::out);
  }

  FileSystemWatcher watcher;
  std::atomic<int> changedCount {0};
  FunctionConnectionGuard g = watcher.notify.connect([&](const std::string &name, int event) {
    lsInfo() << "recreate-notify:" << name << event;
    if (name == f && event == 0) ++changedCount;  // 0 = Changed
  });

  watcher.addPath(f);  // w1, file watch

  // First write: IN_MODIFY(w1) -> append_(w1); IN_CLOSE_WRITE(w1) -> Changed #1.
  {
    File _f {f};
    _f.open(std::ios::binary | std::ios::app);
    _f.write("x", 1);
  }

  // Give the poll-task a chance to drain IN_MODIFY(w1) + IN_CLOSE_WRITE(w1)
  // before we recreate the watch. Poll runs on Main; we are on Main, so we
  // yield via Timer::single(50). 50ms < debounce(1000ms) — the debounce timer
  // is still armed when we recreate, which is exactly the window we want.
  Timer::single(50, [&, f]() {
    // Recreate w1 -> w2 inside the debounce window.
    // removePath(w1) must cancel w1's pending debounce entry (remove_(w1)).
    // addPath() must allocate a fresh Watch* (w2) with the same key.
    watcher.removePath(f);
    watcher.addPath(f);

    // Second write on w2: IN_MODIFY(w2) -> append_(w2);
    // IN_CLOSE_WRITE(w2) -> Changed #2. No duplicate from w1.
    {
      File _f {f};
      _f.open(std::ios::binary | std::ios::app);
      _f.write("y", 1);
    }
  });

  // After debounce(1000ms) from the second write, we_ must be empty
  // (both IN_MODIFY entries were cancelled by their IN_CLOSE_WRITE).
  // Give some margin so we also catch a hypothetical late fire.
  Timer::single(1250, [&]() {
    lsNotice() << "recreate-in-debounce: Changed(f) count =" << changedCount.load();
    EXPECT_MSG(changedCount.load() == 2, "Changed(f) count=" + std::to_string(changedCount.load()) +
                                             " (expected 2: one per write() — IN_CLOSE_WRITE bypasses debounce "
                                             "and emits immediately, cancelling the pending IN_MODIFY entry; "
                                             "a count >2 would mean a dangling Watch* in we_[] emitted an "
                                             "extra Changed; a count <2 would mean a lost close-write event)");
    MainThread::exit();
  });

  MainThread::exec();
}

// FileSystemWatcher

// Scenario A: shared directory watch.
//   f1 and f2 are both pending (do not exist yet), so addPath() registers
//   a single shared directory watch for both. removePath(f1) must NOT tear
//   down the shared watch while f2 still depends on it.
//   After creating f2 the watcher must still report Created(f2).
//
// Scenario B: file watch lifecycle.
//   addPath(f3) on an existing file registers an exclusive file watch.
//   removePath(f3) must release it; re-addPath(f3) must register a fresh
//   one; a single write must then produce exactly one Changed(f3).
//
// Scenario C: delete + recreate.
//   f4 exists, is watched, gets removed, then recreated. Notify must fire
//   for the removed and re-created states without losing the watch.
void test_filesystemwatcher_scenarios() {
  const std::string dir = "/tmp/AsyncFw-test-FileSystemWatcher";
  const std::string f1 = dir + "/file1.txt";
  const std::string f2 = dir + "/file2.txt";
  const std::string f3 = dir + "/file3.txt";
  const std::string f4 = dir + "/file4.txt";

  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  FileSystemWatcher watcher;
  int phase = 0;
  std::atomic<bool> scenarioAOk {false};
  std::atomic<int> scenarioBNotify {0};
  std::atomic<int> scenarioCRemoved {0};
  std::atomic<int> scenarioCCreated {0};

  FunctionConnectionGuard g = watcher.notify.connect([&](const std::string &name, int event) {
    lsInfo() << "notify:" << name << event;
    // event: -1 = Removed, 0 = Changed, 1 = Created.
    if (phase == 0 && name == f2 && event == 1) { scenarioAOk = true; }
    if (phase == 1 && name == f3 && event == 0) { ++scenarioBNotify; }
    if (name == f4 && event == -1) ++scenarioCRemoved;
    if (name == f4 && event == 1) ++scenarioCCreated;
  });

  // ---- Scenario A -----------------------------------------------------
  watcher.addPath(f1);
  watcher.addPath(f2);
  watcher.removePath(f1);
  {
    File _f {f2};
    _f.open(std::ios::binary | std::ios::out);
  }

  // ---- Scenario B (deferred) ------------------------------------------
  Timer::single(100, [&, f3]() {
    phase = 1;
    {
      File _f {f3};
      _f.open(std::ios::binary | std::ios::out);
    }
    watcher.addPath(f3);
    watcher.removePath(f3);
    watcher.addPath(f3);
    {
      File _f {f3};
      _f.open(std::ios::binary | std::ios::out | std::ios::app);
      _f.write("b", 1);
    }
  });

  // ---- Scenario C (delete + recreate) ---------------------------------
  {
    File _f {f4};
    _f.open(std::ios::binary | std::ios::out);
  }
  watcher.addPath(f4);
  std::filesystem::remove(f4);
  Timer::single(100, [f4]() {
    File _f {f4};
    _f.open(std::ios::binary | std::ios::out);
  });

  // ---- Final report ---------------------------------------------------
  Timer::single(1250, [&]() {
    lsNotice() << "Scenario A:" << (scenarioAOk.load() ? "OK" : "BUG (Created(f2) not received)");
    lsNotice() << "Scenario B: Changed(f3) count =" << scenarioBNotify.load();
    lsNotice() << "Scenario C: Removed(f4) =" << scenarioCRemoved.load() << "Created(f4) =" << scenarioCCreated.load();

    EXPECT(scenarioAOk.load());
    EXPECT(scenarioBNotify.load() == 1);
    EXPECT(scenarioCRemoved.load() == 1);
    EXPECT(scenarioCCreated.load() == 1);

    MainThread::exit();
  });

  MainThread::exec();
}

// ============================================================================
// Wildcard — Created fires for each new file, no per-file watch installed.
//
// Regression contract (see linux/FileSystemWatcher.cpp IN_CREATE handler):
//   - Created(f) for every new file in the wildcard directory
//   - Removed(f) for every removed file (IN_DELETE compares by descriptor,
//     works for both wildcard and exact-existing entries)
//   - Changed(f) NEVER fires: wildcard does not install per-file watches,
//     so IN_MODIFY / IN_CLOSE_WRITE never reach the watcher
// ============================================================================
void test_filesystemwatcher_wildcard() {
  const std::string dir = "/tmp/AsyncFw-test-FileSystemWatcher-wildcard";
  const std::string f1 = dir + "/one.txt";
  const std::string f2 = dir + "/two.txt";

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);

  FileSystemWatcher watcher;
  std::atomic<int> createdCount {0};
  std::atomic<int> removedCount {0};
  std::atomic<int> changedCount {0};
  std::mutex m;
  std::set<std::string> createdPaths;

  FunctionConnectionGuard g = watcher.notify.connect([&](const std::string &path, int event) {
    if (event == 1) {
      ++createdCount;
      std::lock_guard<std::mutex> l(m);
      createdPaths.insert(path);
    } else if (event == -1) {
      ++removedCount;
    } else {
      ++changedCount;
    }
  });

  EXPECT_MSG(watcher.addPath(dir + "/*"), "addPath wildcard failed");

  Timer::single(100, [f1]() {
    File _f {f1};
    _f.open(std::ios::binary | std::ios::out);
  });
  Timer::single(200, [f2]() {
    File _f {f2};
    _f.open(std::ios::binary | std::ios::out);
  });
  Timer::single(400, [f1]() { std::filesystem::remove(f1); });
  Timer::single(500, [f2]() { std::filesystem::remove(f2); });

  Timer::single(700, [&, f1, f2]() {
    {
      std::lock_guard<std::mutex> l(m);
      EXPECT_MSG(createdPaths.count(f1) == 1, "Created(" + f1 + ") not observed");
      EXPECT_MSG(createdPaths.count(f2) == 1, "Created(" + f2 + ") not observed");
    }
    EXPECT_MSG(createdCount.load() == 2, "createdCount=" + std::to_string(createdCount.load()) + " (expected 2)");
    EXPECT_MSG(removedCount.load() == 2, "removedCount=" + std::to_string(removedCount.load()) + " (expected 2)");
    EXPECT_MSG(changedCount.load() == 0, "changedCount=" + std::to_string(changedCount.load()) + " — wildcard must not install a per-file watch");
    MainThread::exit();
  });

  MainThread::exec();
}

// ============================================================================
// Exact-missing: adding a path that doesn't exist yet falls back to a
// directory watch (IN_CREATE | IN_DELETE). An UNRELATED file being
// created/deleted in that directory must NOT surface as Created/Removed
// for the watched path.
//
// This is exactly the case that the current linux/FileSystemWatcher.cpp
// IN_CREATE handler must preserve: the `notify(...)` for the exact branch
// is inside `else` (file watch added successfully), and `else if ((*itw)->
// name == "*")` only fires for wildcard entries.
//
// Timeline:
//   100ms: create unrelated.txt (no exact match, no wildcard -> no notify)
//   200ms: delete unrelated.txt (IN_DELETE, `itw` lookup fails -> no notify)
//   400ms: create watched.txt (exact match -> file watch installed ->
//          notify(Created))
//   600ms: verify
// ============================================================================
void test_filesystemwatcher_exact_missing_no_spurious_notify() {
  const std::string dir = "/tmp/AsyncFw-test-FileSystemWatcher-exact-missing";
  const std::string watched = dir + "/watched.txt";
  const std::string unrelated = dir + "/unrelated.txt";

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);

  FileSystemWatcher watcher;
  std::atomic<int> createdCount {0};
  std::atomic<int> removedCount {0};
  std::mutex m;
  std::set<std::string> createdPaths;
  std::set<std::string> removedPaths;

  FunctionConnectionGuard g = watcher.notify.connect([&](const std::string &path, int event) {
    std::lock_guard<std::mutex> l(m);
    if (event == 1) {
      ++createdCount;
      createdPaths.insert(path);
    } else if (event == -1) {
      ++removedCount;
      removedPaths.insert(path);
    }
  });

  EXPECT_MSG(watcher.addPath(watched), "addPath(exact, missing) failed");

  Timer::single(100, [unrelated]() {
    File _f {unrelated};
    _f.open(std::ios::binary | std::ios::out);
  });
  Timer::single(200, [unrelated]() { std::filesystem::remove(unrelated); });
  Timer::single(400, [watched]() {
    File _f {watched};
    _f.open(std::ios::binary | std::ios::out);
  });

  Timer::single(600, [&, watched, unrelated]() {
    std::lock_guard<std::mutex> l(m);
    EXPECT_MSG(createdPaths.count(unrelated) == 0, "spurious Created(" + unrelated + "): exact watcher fired on unrelated file");
    EXPECT_MSG(removedPaths.count(unrelated) == 0, "spurious Removed(" + unrelated + "): exact watcher fired on unrelated file");
    EXPECT_MSG(createdPaths.count(watched) == 1, "Created(" + watched + ") missing — watcher didn't notice its own file");
    EXPECT_MSG(createdCount.load() == 1, "createdCount=" + std::to_string(createdCount.load()) + " (expected 1)");
    MainThread::exit();
  });

  MainThread::exec();
}

void test_filesystemwatcher_exact_missing_changed() {
  const std::string dir = "/tmp/AsyncFw-test-FileSystemWatcher-exact-missing-changed";
  const std::string watched = dir + "/watched.txt";

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);

  FileSystemWatcher watcher;
  std::atomic<int> createdCount {0};
  std::atomic<int> changedCount {0};

  FunctionConnectionGuard g = watcher.notify.connect([&](const std::string &path, int event) {
    if (path != watched) return;
    if (event == 1) ++createdCount;
    if (event == 0) ++changedCount;
  });

  EXPECT_MSG(watcher.addPath(watched), "addPath(exact, missing) failed");

  Timer::single(100, [watched]() {
    File _f(watched);
    _f.open(std::ios::binary | std::ios::out);
    _f.write("initial", 7);
  });

  Timer::single(500, [watched]() {
    File _f(watched);
    _f.open(std::ios::binary | std::ios::out | std::ios::app);
    _f.write("appended", 8);
  });

  // Debounce для IN_MODIFY может отложить Changed; IN_CLOSE_WRITE шлёт сразу.
  // Даём 1500 мс с запасом.
  Timer::single(1500, [&]() {
    EXPECT_MSG(createdCount.load() == 1, "Created count=" + std::to_string(createdCount.load()) + " (expected 1)");
    EXPECT_MSG(changedCount.load() >= 1, "Changed count=" + std::to_string(changedCount.load()) + " — file watch was NOT installed after create (regression: IN_CREATE handler used (*itw)->d < 0, which is never true because d was set to directory fd)");
    MainThread::exit();
  });

  MainThread::exec();
}

// ============================================================================
// Exact-missing file, delete+recreate cycle.
//
// Регрессия: после IN_DELETE_SELF файловый watch снимается, но следующий
// IN_CREATE может не переустановить его (см. предыдущий тест). Дополнительно
// ловим накопление дубликатов `dw` в `wds_` (IN_DELETE_SELF-handler создаёт
// новый `dw` с тем же dir_fd каждый цикл) и потенциальный двойной Removed
// (IN_DELETE от directory watch + IN_DELETE_SELF от file watch).
//
// Ожидание на цикл: 1 Created (IN_CREATE), >= 1 Changed (IN_CLOSE_WRITE
// после модификации), 1 Removed (только IN_DELETE_SELF, без дубля от
// IN_DELETE, т.к. `(*itw)->d` уже восстановлен в dir_fd).
// ============================================================================
void test_filesystemwatcher_exact_recreate_cycle() {
  const std::string dir = "/tmp/AsyncFw-test-FileSystemWatcher-recreate-cycle";
  const std::string watched = dir + "/watched.txt";

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);

  FileSystemWatcher watcher;
  std::atomic<int> createdCount {0};
  std::atomic<int> changedCount {0};
  std::atomic<int> removedCount {0};

  FunctionConnectionGuard g = watcher.notify.connect([&](const std::string &path, int event) {
    if (path != watched) return;
    if (event == FileSystemWatcher::Created) ++createdCount;
    else if (event == FileSystemWatcher::Changed) ++changedCount;
    else if (event == FileSystemWatcher::Removed) ++removedCount;
  });

  EXPECT_MSG(watcher.addPath(watched), "addPath(exact, missing) failed");

  constexpr int kCycles = 3;
  constexpr int kStepMs = 400;  // > 200ms debounce (Qt), IN_CLOSE_WRITE не ждёт

  // Create / Modify / Remove в отдельных Timer'ах: между ними успевает
  // отработать IN_CREATE-обработчик и установить file watch. Первый же
  // write в том же Timer'е (как в test_filesystemwatcher_exact_missing_changed)
  // был бы потерян: IN_MODIFY/IN_CLOSE_WRITE уходят в ядро раньше, чем
  // inotify_add_watch(file) вернётся.
  for (int c = 0; c < kCycles; ++c) {
    const int base = 100 + c * kStepMs * 3;

    // 1. Create (open(out) = O_WRONLY|O_CREAT|O_TRUNC, без write,
    //    сразу close; IN_CREATE приходит, IN_CLOSE_WRITE без write — теряется)
    Timer::single(base, [watched]() {
      File _f(watched);
      _f.open(std::ios::binary | std::ios::out);
    });

    // 2. Modify (open(app) + write; IN_MODIFY + IN_CLOSE_WRITE → Changed)
    Timer::single(base + kStepMs, [watched]() {
      File _f(watched);
      _f.open(std::ios::binary | std::ios::out | std::ios::app);
      _f.write("x", 1);
    });

    // 3. Remove (IN_DELETE_SELF + IN_IGNORED на file watch;
    //    IN_DELETE на directory watch — не должен задвоить Removed)
    Timer::single(base + kStepMs * 2, [watched]() {
      std::error_code _ec;
      std::filesystem::remove(watched, _ec);
    });
  }

  // Дожидаемся последнего Removed + margin на debounce
  Timer::single(100 + kCycles * kStepMs * 3 + 1500, [&]() {
    lsNotice() << "recreate-cycle: Created=" << createdCount.load() << " Changed=" << changedCount.load() << " Removed=" << removedCount.load() << " (expected: Created=" << kCycles << " Removed=" << kCycles << " Changed>=" << kCycles << ")";

    EXPECT_MSG(createdCount.load() == kCycles, "Created=" + std::to_string(createdCount.load()) + " (expected " + std::to_string(kCycles) + ")");
    EXPECT_MSG(removedCount.load() == kCycles, "Removed=" + std::to_string(removedCount.load()) + " (expected " + std::to_string(kCycles) +
                                                   "; duplicate Removed means IN_DELETE and IN_DELETE_SELF "
                                                   "both notified for the same file)");
    EXPECT_MSG(changedCount.load() >= kCycles, "Changed=" + std::to_string(changedCount.load()) + " (expected >= " + std::to_string(kCycles) +
                                                   "; file watch was not installed after recreate "
                                                   "in one of the cycles)");

    MainThread::exit();
  });

  MainThread::exec();
}

// ============================================================================
// Exact + Wildcard coexistence: exact match takes priority; the wildcard
// branch must fire only for files NOT covered by an exact entry.
//
// This pins the `else if ((*itw)->name == "*")` branch: without it,
// a file that doesn't match any exact entry would silently disappear
// when both entries are registered in the same directory.
//
//   addPath(dir/watched.txt) + addPath(dir/*)
//   create other.txt  -> wildcard branch fires: Created(other.txt)
//   create watched.txt -> exact branch fires: Created(watched.txt),
//                         NOT also Created(watched.txt) from wildcard
// ============================================================================
void test_filesystemwatcher_exact_and_wildcard() {
  const std::string dir = "/tmp/AsyncFw-test-FileSystemWatcher-exact-wildcard";
  const std::string watched = dir + "/watched.txt";
  const std::string other = dir + "/other.txt";

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);

  FileSystemWatcher watcher;
  std::atomic<int> watchedCount {0};
  std::atomic<int> otherCount {0};

  FunctionConnectionGuard g = watcher.notify.connect([&](const std::string &path, int event) {
    if (event != 1) return;
    if (path == watched) ++watchedCount;
    else if (path == other) ++otherCount;
  });

  EXPECT_MSG(watcher.addPath(watched), "addPath(exact) failed");
  EXPECT_MSG(watcher.addPath(dir + "/*"), "addPath(wildcard) failed");

  Timer::single(100, [other]() {
    File _f {other};
    _f.open(std::ios::binary | std::ios::out);
  });
  Timer::single(300, [watched]() {
    File _f {watched};
    _f.open(std::ios::binary | std::ios::out);
  });

  Timer::single(500, [&]() {
    EXPECT_MSG(otherCount.load() == 1, "Created(other.txt) count=" + std::to_string(otherCount.load()) + " (expected 1: wildcard branch)");
    EXPECT_MSG(watchedCount.load() == 1, "Created(watched.txt) count=" + std::to_string(watchedCount.load()) + " (expected 1: exact branch takes priority, no double-notify)");
    MainThread::exit();
  });

  MainThread::exec();
}
#endif

// ============================================================================
// Group D. Coroutine — TST (copy/move semantics of coInvoke)
// ============================================================================
//
// coInvoke is single-shot dispatch to exactly one callable. Its argument
// handling is deliberately minimal — no intermediate tuple copy, no apply
// move:
//
//   coInvoke(f, args...) forwards its arguments into
//   CoroutineInvokeAwait<R(Args...)> with `Args` deduced as forwarding-refs:
//     - lvalue arg  → Args = TST&   → tuple<TST&>   holds a *reference*
//     - xvalue arg  → Args = TST&&  → tuple<TST&&>  holds a *reference*
//
//   At resume, await_suspend does std::apply(*f_, std::move(a_)). Because
//   the tuple elements are references, std::move(a_) yields the same
//   lvalue/xvalue reference — the reference itself is moved, not the TST.
//   The callable's value-parameter is then initialized directly from that
//   reference, performing exactly one copy (lvalue) or one move (xvalue).
//
// Net cost (single value-param callable):
//   lvalue arg: 1 copy  (into callable value-param); caller intact.
//   xvalue arg: 1 move  (into callable value-param); caller moved-from.
//
// IMPORTANT — lifetime contract:
//   The tuple holds a reference, not an owning copy. The argument MUST stay
//   alive until the co_await completes. This is fine in normal usage where
//   the caller does `co_await coInvoke(f, arg)` and `arg` is a local that
//   lives across the await; it is NOT safe to hand coInvoke a temporary
//   that would outlive the enclosing scope before resume_queued delivers
//   the continuation.
//
//   This is a deliberate single-shot optimization — unlike
//   FunctionConnector multicast, where any intermediate move would
//   move-steal from subsequent subscribers (see the CRITICAL WARNING in
//   core/invocable.hpp). Any change to this contract MUST be reflected
//   here in the counters below.
//
// Return-by-value: promise().setData(std::any(result)) copies/moves into
// the std::any; data<R>() returns by value (another copy). Treated as part
// of the dispatch cost, not a leak — liveDelta still returns to baseline.

// coInvoke to the global ThreadPool, lvalue TST argument.
// The caller's TST must not become moved-from: the tuple holds a reference,
// and only the callable's value-param takes a copy.
void test_coroutine_coInvoke_pool_lvalue_tst() {
  TSTMeter meter;
  {
    std::atomic<bool> finished {false};
    std::atomic<int> seenVal {-1};

    Thread driver("co-pool-lv");
    driver.start();
    driver.invoke([&]() {
      auto coro = [&]() -> CoroutineTask<> {
        TST arg {7};
        int c0 = TST::copies_.load();
        int m0 = TST::moves_.load();
        co_await coInvoke([&](TST t) { seenVal = t.val; }, arg);
        int c = TST::copies_.load() - c0;
        int m = TST::moves_.load() - m0;
        // lvalue arg: 1 copy into the callable's value-param.
        // Zero moves: tuple<TST&> only holds a reference, caller untouched.
        EXPECT_MSG(c == 1, "copies delta=" + std::to_string(c) + " (expected 1: value-param copy)");
        EXPECT_MSG(m == 0, "moves delta=" + std::to_string(m) + " (expected 0: caller intact)");
        EXPECT(!isMovedFrom(arg));
        EXPECT(arg.val == 7);
        finished = true;
      };
      coro().wait();
    });

    EXPECT(wait_for([&] { return finished.load(); }));
    EXPECT(seenVal.load() == 7);
    driver.invoke([]() {}, true);  // barrier before ~driver
  }
  EXPECT(meter.liveDelta() == 0);
}

// coInvoke to the global ThreadPool, xvalue TST argument.
// The caller's object becomes moved-from (value-param move); the tuple
// itself only holds a reference, so no additional move is produced.
void test_coroutine_coInvoke_pool_xvalue_tst() {
  TSTMeter meter;
  {
    std::atomic<bool> finished {false};
    std::atomic<int> seenVal {-1};

    Thread driver("co-pool-xv");
    driver.start();
    driver.invoke([&]() {
      auto coro = [&]() -> CoroutineTask<> {
        TST arg {7};
        int c0 = TST::copies_.load();
        int m0 = TST::moves_.load();
        co_await coInvoke([&](TST t) { seenVal = t.val; }, std::move(arg));
        int c = TST::copies_.load() - c0;
        int m = TST::moves_.load() - m0;
        // xvalue arg: 1 move into the callable's value-param.
        // Zero copies: tuple<TST&&> only holds a reference.
        EXPECT_MSG(c == 0, "copies delta=" + std::to_string(c) + " (expected 0)");
        EXPECT_MSG(m == 1, "moves delta=" + std::to_string(m) + " (expected 1: value-param move)");
        EXPECT(isMovedFrom(arg));
        finished = true;
      };
      coro().wait();
    });

    EXPECT(wait_for([&] { return finished.load(); }));
    EXPECT(seenVal.load() == 7);
    driver.invoke([]() {}, true);
  }
  EXPECT(meter.liveDelta() == 0);
}

// coInvoke to a specific AsyncFw::Thread, lvalue TST argument.
// Same copy/move contract as the pool overload; the only difference is the
// target thread. Also verifies that the callable ran on `target`.
void test_coroutine_coInvoke_thread_lvalue_tst() {
  TSTMeter meter;
  {
    Thread target("co-target-lv");
    target.start();

    std::atomic<bool> finished {false};
    std::atomic<int> seenVal {-1};
    std::atomic<AbstractThread *> observed {};
    const AbstractThread *expected = &target;

    Thread driver("co-driver-lv");
    driver.start();
    driver.invoke([&]() {
      auto coro = [&]() -> CoroutineTask<> {
        TST arg {7};
        int c0 = TST::copies_.load();
        int m0 = TST::moves_.load();
        co_await coInvoke(&target, [&](TST t) {
          seenVal = t.val;
          observed = AbstractThread::current();
        }, arg);
        int c = TST::copies_.load() - c0;
        int m = TST::moves_.load() - m0;
        EXPECT_MSG(c == 1, "copies delta=" + std::to_string(c) + " (expected 1: value-param copy)");
        EXPECT_MSG(m == 0, "moves delta=" + std::to_string(m) + " (expected 0: caller intact)");
        EXPECT(!isMovedFrom(arg));
        finished = true;
      };
      coro().wait();
    });

    EXPECT(wait_for([&] { return finished.load(); }));
    EXPECT(seenVal.load() == 7);
    EXPECT(observed.load() == expected);
    driver.invoke([]() {}, true);
  }
  EXPECT(meter.liveDelta() == 0);
}

// coInvoke to a specific AsyncFw::Thread, xvalue TST argument.
void test_coroutine_coInvoke_thread_xvalue_tst() {
  TSTMeter meter;
  {
    Thread target("co-target-xv");
    target.start();

    std::atomic<bool> finished {false};
    std::atomic<int> seenVal {-1};

    Thread driver("co-driver-xv");
    driver.start();
    driver.invoke([&]() {
      auto coro = [&]() -> CoroutineTask<> {
        TST arg {7};
        int c0 = TST::copies_.load();
        int m0 = TST::moves_.load();
        co_await coInvoke(&target, [&](TST t) { seenVal = t.val; }, std::move(arg));
        int c = TST::copies_.load() - c0;
        int m = TST::moves_.load() - m0;
        EXPECT_MSG(c == 0, "copies delta=" + std::to_string(c) + " (expected 0)");
        EXPECT_MSG(m == 1, "moves delta=" + std::to_string(m) + " (expected 1: value-param move)");
        EXPECT(isMovedFrom(arg));
        finished = true;
      };
      coro().wait();
    });

    EXPECT(wait_for([&] { return finished.load(); }));
    EXPECT(seenVal.load() == 7);
    driver.invoke([]() {}, true);
  }
  EXPECT(meter.liveDelta() == 0);
}

// coInvoke returning TST by value. The result travels through
// promise().setData(std::any) and data<TST>(), which copies/moves into the
// std::any (and back out). We only assert semantic correctness: the value
// round-trips intact and no TST leaks. Exact copy counts are intentionally
// not pinned — they depend on std::any internals, not on coInvoke logic.
void test_coroutine_coInvoke_returns_tst() {
  TSTMeter meter;
  {
    std::atomic<bool> finished {false};
    std::atomic<int> resultVal {-1};

    Thread driver("co-return-tst");
    driver.start();
    driver.invoke([&]() {
      auto coro = [&]() -> CoroutineTask<> {
        TST r = co_await coInvoke([]() -> TST { return TST {42}; });
        resultVal = r.val;
        finished = true;
      };
      coro().wait();
    });

    EXPECT(wait_for([&] { return finished.load(); }));
    EXPECT(resultVal.load() == 42);
    driver.invoke([]() {}, true);
  }
  EXPECT(meter.liveDelta() == 0);
}

// coInvoke where the callable captures a TST by value (mirrors the
// example/CoroutineInvoke pattern). The capture must survive the await.
void test_coroutine_coInvoke_lambda_capture_tst() {
  TSTMeter meter;
  {
    std::atomic<bool> finished {false};
    std::atomic<int> captureSeenVal {-1};
    std::atomic<int> argSeenVal {-1};

    Thread driver("co-cap-tst");
    driver.start();
    driver.invoke([&]() {
      auto coro = [&]() -> CoroutineTask<> {
        TST cap {111};
        auto lambda = [&, cap](TST t) {
          captureSeenVal = cap.val;
          argSeenVal = t.val;
        };
        TST arg {42};
        co_await coInvoke(lambda, arg);
        EXPECT(!isMovedFrom(cap));
        EXPECT(cap.val == 111);
        EXPECT(!isMovedFrom(arg));
        finished = true;
      };
      coro().wait();
    });

    EXPECT(wait_for([&] { return finished.load(); }));
    EXPECT(captureSeenVal.load() == 111);
    EXPECT(argSeenVal.load() == 42);
    driver.invoke([]() {}, true);
  }
  EXPECT(meter.liveDelta() == 0);
}

// ============================================================================
// Group E. Rrd — count()/first_/read()/readFromArray with sequential and
// sparse fills.
// ============================================================================
//
// count_() = (first_ == 0) ? 0 : last_ - first_ + 1.
// readFromArray(i) = dataBase[(1 + last_ + i - count_()) % dbSize]
//                  = dataBase[(first_ + i) % dbSize]   (identical).
//
// Invariants pinned here:
//   Sequential auto-index (Log):    first_ = 1, count_ = min(last_, dbSize)
//   Sequential wrapped:             first_ = last_ - dbSize + 1, count_ = dbSize
//   Sparse explicit (RrdClient sync): first_ = first_appended_pos
//   read(index < first_) must clamp to first_, NOT return empty prefix
//   clear(): first_ = last_ = 0
//   Rrd(0, fn)  → readOnly view; file must not be overwritten

static std::string rrdItemStr(const Rrd::Item &it) { return std::string(it.begin(), it.end()); }

class RrdT : public Rrd {
public:
  using Rrd::readFromArray;
  using Rrd::Rrd;
  using Rrd::writeToArray;
};

// Baseline: auto-index appends keep count == number of appends.
void test_rrd_sequential_append() {
  RrdT rrd(10);
  EXPECT(rrd.count() == 0);
  EXPECT(rrd.lastIndex() == 0);

  for (int i = 1; i <= 5; ++i) rrd.append(DataArray(std::to_string(i)));

  EXPECT(rrd.count() == 5);
  EXPECT(rrd.lastIndex() == 5);
  for (int i = 0; i < 5; ++i) { EXPECT_MSG(rrdItemStr(rrd.readFromArray(i)) == std::to_string(i + 1), "readFromArray(" + std::to_string(i) + ")"); }
}

// Baseline: ring wrap caps count at dbSize and keeps the newest dbSize items.
void test_rrd_sequential_wrap() {
  RrdT rrd(10);
  for (int i = 1; i <= 15; ++i) rrd.append(DataArray(std::to_string(i)));

  EXPECT(rrd.count() == 10);
  EXPECT(rrd.lastIndex() == 15);
  EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "6", "readFromArray(0)=" + rrdItemStr(rrd.readFromArray(0)));
  EXPECT_MSG(rrdItemStr(rrd.readFromArray(9)) == "15", "readFromArray(9)=" + rrdItemStr(rrd.readFromArray(9)));
}

// clear() resets first_ and last_ together.
void test_rrd_clear() {
  RrdT rrd(10);
  for (int i = 1; i <= 5; ++i) rrd.append(DataArray(std::to_string(i)));
  EXPECT(rrd.count() == 5);

  rrd.clear();
  EXPECT(rrd.count() == 0);
  EXPECT(rrd.lastIndex() == 0);

  for (int i = 1; i <= 3; ++i) rrd.append(DataArray(std::to_string(100 + i)));
  EXPECT(rrd.count() == 3);
  EXPECT(rrd.lastIndex() == 3);
  EXPECT(rrdItemStr(rrd.readFromArray(0)) == "101");
  EXPECT(rrdItemStr(rrd.readFromArray(2)) == "103");
}

// read() clamp: index < first_ must clamp to first_, not return empty prefix.
// Pre-fix, read(list, 3101) with first_=4001/last_=4100 returned 1000 items
// (900 empty + 100 real); post-fix returns just the 100 real ones.
void test_rrd_read_clamp_to_first() {
  Rrd rrd(1000, 1, 0);  // interval_ = 1 → explicit index allowed
  for (uint64_t i = 0; i < 100; ++i) { rrd.append(DataArray(std::to_string(4001 + i)), 4001 + i); }
  EXPECT(rrd.count() == 100);
  EXPECT(rrd.lastIndex() == 4100);

  DataArrayList list;
  uint64_t lastRead = rrd.read(&list, 3101, 0, nullptr);

  EXPECT_MSG(list.size() == 100, "list.size()=" + std::to_string(list.size()));
  EXPECT_MSG(lastRead == 4100, "lastRead=" + std::to_string(lastRead));
  if (list.size() == 100) {
    EXPECT_MSG(rrdItemStr(list[0]) == "4001", "list[0]=\"" + rrdItemStr(list[0]) + "\"");
    EXPECT_MSG(rrdItemStr(list[99]) == "4100", "list[99]=\"" + rrdItemStr(list[99]) + "\"");
  }
}

// Save/load roundtrip for a contiguous wrapped Log. readFromFile must
// reconstruct first_ = last_ - dbSize + 1 for full ring. Works today.
void test_rrd_file_roundtrip_contiguous() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-contiguous.db";
  std::filesystem::remove(fn);

  {
    RrdT rrd(1000, fn);
    for (int i = 1; i <= 5000; ++i) rrd.append(DataArray(std::to_string(i)));
    EXPECT(rrd.count() == 1000);
    EXPECT(rrd.lastIndex() == 5000);
    rrd.save();
  }

  {
    RrdT rrd(1000, fn);
    EXPECT(rrd.lastIndex() == 5000);
    EXPECT_MSG(rrd.count() == 1000, "count() after reload=" + std::to_string(rrd.count()));
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "4001", "readFromArray(0)=\"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(999)) == "5000", "readFromArray(999)=\"" + rrdItemStr(rrd.readFromArray(999)) + "\"");
  }

  std::filesystem::remove(fn);
}

// Rrd(0, fn) is a read-only view: it must load the existing file, set
// dbSize from the payload, and NOT overwrite the file on destruction.
void test_rrd_readonly_load_contiguous() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-readonly.db";
  std::filesystem::remove(fn);

  {
    Rrd writer(1000, fn);
    for (int i = 1; i <= 5000; ++i) writer.append(DataArray(std::to_string(i)));
    writer.save();
  }

  const auto sizeBefore = std::filesystem::file_size(fn);

  {
    RrdT view(0, fn);  // readOnly
    EXPECT(view.count() == 1000);
    EXPECT(view.lastIndex() == 5000);
    EXPECT_MSG(rrdItemStr(view.readFromArray(0)) == "4001", "readFromArray(0) in read-only view");
    EXPECT_MSG(rrdItemStr(view.readFromArray(999)) == "5000", "readFromArray(999) in read-only view");
  }

  const auto sizeAfter = std::filesystem::file_size(fn);
  EXPECT_MSG(sizeBefore == sizeAfter, "file was modified by ~Rrd: before=" + std::to_string(sizeBefore) + " after=" + std::to_string(sizeAfter) + " (Rrd(0, fn) must be read-only)");

  std::filesystem::remove(fn);
}

// Contract for interval_ == 0 (auto-index mode):
//   - empty DB (last_ == 0): any explicit index is allowed (seeds first_/last_,
//     used by RrdClient to start from an arbitrary server position);
//   - non-empty DB: explicit index must be last_ + 1 (sequential only).
void test_rrd_append_explicit_index_auto_mode() {
  RrdT rrd(1000);  // interval_ == 0

  // 1. Empty DB: any explicit index is allowed.
  rrd.append(DataArray("5000"), 5000);
  EXPECT(rrd.count() == 1);
  EXPECT(rrd.lastIndex() == 5000);
  EXPECT(rrdItemStr(rrd.readFromArray(0)) == "5000");

  // 2. Non-empty DB, sequential explicit index: allowed.
  rrd.append(DataArray("5001"), 5001);
  EXPECT(rrd.count() == 2);
  EXPECT(rrd.lastIndex() == 5001);
  EXPECT(rrdItemStr(rrd.readFromArray(1)) == "5001");

  // 3. Non-empty DB, forward jump: rejected.
  rrd.append(DataArray("bad-forward"), 6000);
  EXPECT(rrd.count() == 2);
  EXPECT(rrd.lastIndex() == 5001);

  // 4. Non-empty DB, duplicate: rejected.
  rrd.append(DataArray("bad-duplicate"), 5001);
  EXPECT(rrd.count() == 2);
  EXPECT(rrd.lastIndex() == 5001);

  // 5. Non-empty DB, rewind: rejected.
  rrd.append(DataArray("bad-rewind"), 5000);
  EXPECT(rrd.count() == 2);
  EXPECT(rrd.lastIndex() == 5001);

  // 6. Auto-index after explicit: continues from last_ + 1.
  rrd.append(DataArray("5002"));
  EXPECT(rrd.count() == 3);
  EXPECT(rrd.lastIndex() == 5002);
  EXPECT(rrdItemStr(rrd.readFromArray(2)) == "5002");
}

// Auto-index contiguous fill: count == min(lastIndex, dbSize).
// This is exactly the RrdClient-after-migration pattern: client dbSize=1000,
// server at 5000, client receives last 1000 records and appends them without
// an explicit index; server position is tracked in RrdClient::lastTime, not
// in Rrd::lastIndex.
void test_rrd_append_auto_index_matches_rrdclient() {
  RrdT client(1000);

  const uint64_t serverFirst = 4001;
  const uint64_t serverLast = 5000;
  for (uint64_t p = serverFirst; p <= serverLast; ++p) { client.append(DataArray(std::to_string(p))); }

  EXPECT(client.count() == 1000);
  EXPECT_MSG(client.lastIndex() == 1000, "lastIndex=" + std::to_string(client.lastIndex()) + " (local counter, not server position)");
  EXPECT_MSG(rrdItemStr(client.readFromArray(0)) == std::to_string(serverFirst), "readFromArray(0)=\"" + rrdItemStr(client.readFromArray(0)) + "\"");
  EXPECT_MSG(rrdItemStr(client.readFromArray(999)) == std::to_string(serverLast), "readFromArray(999)=\"" + rrdItemStr(client.readFromArray(999)) + "\"");
}

// interval > 0 allows explicit index. Gaps (fill == 0) are cleared but remain
// inside the addressable range [first_, last_]; count() covers the full span,
// consumers filter empty items.
void test_rrd_append_explicit_index_with_interval() {
  RrdT rrd(1000, 1, 0);  // interval = 1, fill = 0
  rrd.append(DataArray("100"), 100);
  rrd.append(DataArray("200"), 200);
  rrd.append(DataArray("400"), 400);

  EXPECT(rrd.lastIndex() == 400);
  EXPECT_MSG(rrd.count() == 301, "count=" + std::to_string(rrd.count()) + " (span [first_=100, last_=400] includes cleared gaps)");
  EXPECT(rrdItemStr(rrd.readFromArray(0)) == "100");
  EXPECT(rrdItemStr(rrd.readFromArray(1)) == "");  // gap 101..199
  EXPECT(rrdItemStr(rrd.readFromArray(100)) == "200");
  EXPECT(rrdItemStr(rrd.readFromArray(101)) == "");  // gap 201..399
  EXPECT(rrdItemStr(rrd.readFromArray(300)) == "400");
}

// Save/load for interval > 0 with sparse positions: first_ is persisted
// (saveToFile writes it when interval_ || fill), reload preserves exact layout.
void test_rrd_file_roundtrip_sparse_time_based() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-sparse-time.db";
  std::filesystem::remove(fn);

  {
    RrdT rrd(1000, 1, 0, fn);
    rrd.append(DataArray("100"), 100);
    rrd.append(DataArray("200"), 200);
    rrd.append(DataArray("400"), 400);
    EXPECT(rrd.count() == 301);
    EXPECT(rrd.lastIndex() == 400);
    rrd.save();
  }

  {
    RrdT rrd(1000, 1, 0, fn);
    EXPECT_MSG(rrd.lastIndex() == 400, "lastIndex after reload=" + std::to_string(rrd.lastIndex()));
    EXPECT_MSG(rrd.count() == 301, "count after reload=" + std::to_string(rrd.count()));
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "100", "readFromArray(0) after reload");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(1)) == "", "readFromArray(1) after reload (gap)");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(100)) == "200", "readFromArray(100) after reload");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(300)) == "400", "readFromArray(300) after reload");
  }

  std::filesystem::remove(fn);
}

// Regression: sparse positions >= dbSize. Without first_ persisted, the
// wrap fallback (last_ - dbSize + 1) understates first_ for sparse fills
// that started above dbSize. With first_ stored, the exact position is
// preserved.
void test_rrd_file_roundtrip_sparse_offset() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-sparse-offset.db";
  std::filesystem::remove(fn);

  {
    RrdT rrd(1000, 1, 0, fn);  // interval_ > 0, dbSize = 1000
    rrd.append(DataArray("1001"), 1001);
    rrd.append(DataArray("1101"), 1101);
    rrd.append(DataArray("1301"), 1301);
    EXPECT(rrd.count() == 301);
    EXPECT(rrd.lastIndex() == 1301);
    rrd.save();
  }

  {
    RrdT rrd(1000, 1, 0, fn);
    EXPECT_MSG(rrd.lastIndex() == 1301, "lastIndex after reload=" + std::to_string(rrd.lastIndex()));
    EXPECT_MSG(rrd.count() == 301, "count after reload=" + std::to_string(rrd.count()) + " (sparse positions > dbSize: first_ must be 1001, not last_ - dbSize + 1 = 302)");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "1001", "readFromArray(0) after reload=\"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(200)) == "", "readFromArray(200) after reload=\"" + rrdItemStr(rrd.readFromArray(200)) + "\" (gap at position 1201)");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(300)) == "1301", "readFromArray(300) after reload=\"" + rrdItemStr(rrd.readFromArray(300)) + "\"");
  }

  std::filesystem::remove(fn);
}

// Edge: single record at position == dbSize. Without first_ persisted,
// wrap fallback gives first_ = dbSize - dbSize + 1 = 1 (off-by-(dbSize-1)).
void test_rrd_file_roundtrip_first_equals_dbsize() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-first-eq-db.db";
  std::filesystem::remove(fn);

  {
    RrdT rrd(10, 1, 0, fn);
    rrd.append(DataArray("data"), 10);  // pos == dbSize
    EXPECT(rrd.count() == 1);
    EXPECT(rrd.lastIndex() == 10);
    rrd.save();
  }

  {
    RrdT rrd(10, 1, 0, fn);
    EXPECT_MSG(rrd.count() == 1, "count=" + std::to_string(rrd.count()) + " (was: fallback wrap = 10)");
    EXPECT_MSG(rrd.lastIndex() == 10, "lastIndex=" + std::to_string(rrd.lastIndex()));
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "data", "readFromArray(0)=\"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
  }

  std::filesystem::remove(fn);
}

// Regression: interval_ > 0, fill == 0, first_ falls into a cleared gap after
// wrap. Without first_ persisted in the file, scan-based reconstruction of
// readFromFile() picked the only non-empty slot (position last_), collapsing
// count() to 1.
//
// Scenario (matches example/misc/main.cpp repro):
//   Rrd(10, 1, 0, fn):
//     append("A", 1)   -> first_=1,  last_=1,  slot 1 = "A"
//     append("B", 21)  -> first_=12, last_=21, slot 1 = "B" ("A" overwritten
//                         by wrap), slots 2..9 and 0 cleared (gap 12..20)
//   pre-save count() = 21 - 12 + 1 = 10.
//
// With the fix, saveToFile() writes first_ for interval_ > 0 and readFromFile()
// restores it; without the fix, scan picks first_ = 21 -> count() = 1.
//
// No MainThread::exec() involved — pure save/reload.
void test_rrd_first_persisted_sparse() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-first-sparse.db";
  std::filesystem::remove(fn);

  // ---- Phase 1: build sparse DB and save -----------------------------
  {
    RrdT rrd(10, 1, 0, fn);
    rrd.append(DataArray("A"), 1);
    rrd.append(DataArray("B"), 21);

    EXPECT_MSG(rrd.lastIndex() == 21, "pre-save lastIndex=" + std::to_string(rrd.lastIndex()));
    EXPECT_MSG(rrd.count() == 10, "pre-save count=" + std::to_string(rrd.count()));
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "", "pre-save readFromArray(0) (gap at position 12), got \"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(9)) == "B", "pre-save readFromArray(9) (position 21), got \"" + rrdItemStr(rrd.readFromArray(9)) + "\"");
    rrd.save();
  }

  // ---- Phase 2: reload (read-write) ----------------------------------
  {
    RrdT rrd(10, 1, 0, fn);
    EXPECT_MSG(rrd.lastIndex() == 21, "lastIndex after reload=" + std::to_string(rrd.lastIndex()));
    EXPECT_MSG(rrd.count() == 10, "count after reload=" + std::to_string(rrd.count()) +
                                      " (expected 10; without first_ persisted, scan-based reconstruction "
                                      "picks first_=21 because only slot 1 (= position 21) is non-empty)");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "", "readFromArray(0) after reload (gap at position 12), got \"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(9)) == "B", "readFromArray(9) after reload (position 21), got \"" + rrdItemStr(rrd.readFromArray(9)) + "\"");
  }

  // ---- Phase 3: reload (read-only, dbSize taken from the file) -------
  // Rrd(0, fn) must not modify the file and must restore first_ too.
  const auto sizeBefore = std::filesystem::file_size(fn);
  {
    RrdT view(0, fn);  // readOnly
    EXPECT_MSG(view.lastIndex() == 21, "read-only lastIndex=" + std::to_string(view.lastIndex()));
    EXPECT_MSG(view.count() == 10, "read-only count=" + std::to_string(view.count()));
    EXPECT_MSG(rrdItemStr(view.readFromArray(0)) == "", "read-only readFromArray(0) (gap at position 12)");
    EXPECT_MSG(rrdItemStr(view.readFromArray(9)) == "B", "read-only readFromArray(9) (position 21)");
  }
  const auto sizeAfter = std::filesystem::file_size(fn);
  EXPECT_MSG(sizeBefore == sizeAfter, "read-only reload modified the file: before=" + std::to_string(sizeBefore) + " after=" + std::to_string(sizeAfter));

  std::filesystem::remove(fn);
}

// Empty DB after reload: last_ == 0 must not overflow first_.
void test_rrd_reload_empty() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-reload-empty.db";
  std::filesystem::remove(fn);
  {
    Rrd r(10, 0, 0, fn);
    r.save();
  }
  Rrd r(10, 0, 0, fn);
  EXPECT(r.count() == 0);
  EXPECT(r.lastIndex() == 0);
  std::filesystem::remove(fn);
}

// Single item at pos 1 (Log with 1 message).
void test_rrd_reload_single_at_one() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-reload-single1.db";
  std::filesystem::remove(fn);
  {
    RrdT r(1000, 0, 0, fn);
    r.append(DataArray("x"), 1);
    r.save();
  }
  RrdT r(1000, 0, 0, fn);
  EXPECT_MSG(r.count() == 1, "count=" + std::to_string(r.count()));
  EXPECT(r.lastIndex() == 1);
  EXPECT(rrdItemStr(r.readFromArray(0)) == "x");
  std::filesystem::remove(fn);
}

// Single item at pos N > 1 (RrdClient with one server record).
void test_rrd_reload_single_at_high() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-reload-singleN.db";
  std::filesystem::remove(fn);
  {
    RrdT r(1000, 0, 0, fn);
    r.append(DataArray("x"), 5000);
    r.save();
  }
  RrdT r(1000, 0, 0, fn);
  EXPECT_MSG(r.count() == 1, "count=" + std::to_string(r.count()));
  EXPECT(r.lastIndex() == 5000);
  EXPECT(rrdItemStr(r.readFromArray(0)) == "x");
  std::filesystem::remove(fn);
}

// Regression: interval_ > 0, span < dbSize, P > 1. Formula
// max(1, last_ - dbSize + 1) understates first_ because the ring hasn't
// wrapped yet, and scan is not available (interval_ > 0 path only has the
// formula fallback). The only reliable source is first_ persisted in the file.
//
//   Rrd(10, 1, 0, fn):
//     append("x", 5)   -> first_=5,  last_=5
//     append("y", 8)   -> first_=5,  last_=8, span=4 < dbSize=10
//   real count() = 4.
//   Without first_ in file: formula gives first_=1, count()=8 (wrong).
void test_rrd_first_persisted_unwrapped() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-first-unwrapped.db";
  std::filesystem::remove(fn);

  {
    RrdT rrd(10, 1, 0, fn);
    rrd.append(DataArray("x"), 5);
    rrd.append(DataArray("y"), 8);
    EXPECT_MSG(rrd.count() == 4, "pre-save count=" + std::to_string(rrd.count()));
    EXPECT_MSG(rrd.lastIndex() == 8, "pre-save lastIndex=" + std::to_string(rrd.lastIndex()));
    rrd.save();
  }

  {
    RrdT rrd(10, 1, 0, fn);
    EXPECT_MSG(rrd.lastIndex() == 8, "lastIndex after reload=" + std::to_string(rrd.lastIndex()));
    EXPECT_MSG(rrd.count() == 4, "count after reload=" + std::to_string(rrd.count()) + " (span=4 < dbSize=10; formula would give 8; only persisted first_=5 is correct)");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "x", "readFromArray(0) after reload=\"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(3)) == "y", "readFromArray(3) after reload=\"" + rrdItemStr(rrd.readFromArray(3)) + "\"");
  }

  std::filesystem::remove(fn);
}

// interval_ == 0 with explicit sequential indices starting at 4001.
// Scan must find first_=4001; the formula would give last_ - dbSize + 1 = 3101.
// Pins the interval_==0 branch: it must use scan, not the formula.
void test_rrd_interval_zero_sparse_start() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-i0-sparse.db";
  std::filesystem::remove(fn);

  {
    RrdT rrd(1000, 0, 0, fn);
    for (uint64_t i = 0; i < 100; ++i) rrd.append(DataArray(std::to_string(4001 + i)), 4001 + i);
    EXPECT_MSG(rrd.count() == 100, "pre-save count=" + std::to_string(rrd.count()));
    EXPECT_MSG(rrd.lastIndex() == 4100, "pre-save lastIndex=" + std::to_string(rrd.lastIndex()));
    rrd.save();
  }

  {
    RrdT rrd(1000, 0, 0, fn);
    EXPECT_MSG(rrd.count() == 100, "count after reload=" + std::to_string(rrd.count()) + " (interval_=0 must use scan; formula would give last_-dbSize+1 = 3101)");
    EXPECT_MSG(rrd.lastIndex() == 4100, "lastIndex after reload=" + std::to_string(rrd.lastIndex()));
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "4001", "readFromArray(0) after reload=\"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
    EXPECT_MSG(rrdItemStr(rrd.readFromArray(99)) == "4100", "readFromArray(99) after reload=\"" + rrdItemStr(rrd.readFromArray(99)) + "\"");
  }

  std::filesystem::remove(fn);
}

// Build a legacy Rrd file at `fn` with the pre-first_ layout:
//   [last_][dataBase]            (no first_ trailer)
// compressed exactly like Rrd::saveToFile. Read-side should detect the
// missing trailer (DataStream::end() right after >> dataBase) and fall back
// to scan (interval_ == 0) or formula (interval_ > 0). Pins backward
// compatibility of Rrd::readFromFile.
static void writeLegacyRrdFile(const std::string &fn, uint64_t last, const DataArrayList &db) {
  DataStream ds;
  ds << last;
  ds << db;
  DataArray buf = DataArray::compress(ds.array());
  std::ofstream f(fn, std::ios::binary);
  f.write(reinterpret_cast<const char *>(buf.data()), buf.size());
}

// Legacy file, interval_ == 0, ring wrapped (span == dbSize).
// Scan must reconstruct first_ = last_ - dbSize + 1 = 191, matching what
// saveToFile would have written if first_ had been persisted. This is the
// Log-with-many-messages pattern: old Log files (before first_ was added)
// must still load without losing records.
//
// Physical db layout (slot = pos % dbSize):
//   db[0]="200", db[1]="191", db[2]="192", ..., db[9]="199"
//   first_=191, last_=200
void test_rrd_legacy_file_interval0_wrapped() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-legacy-i0-wrap.db";
  std::filesystem::remove(fn);

  DataArrayList db;
  db.resize(10);
  for (uint64_t p = 191; p <= 200; ++p) db[p % 10] = DataArray(std::to_string(p));
  writeLegacyRrdFile(fn, 200, db);

  RrdT rrd(10, 0, 0, fn);  // interval_ == 0 -> scan branch
  EXPECT_MSG(rrd.lastIndex() == 200, "lastIndex=" + std::to_string(rrd.lastIndex()));
  EXPECT_MSG(rrd.count() == 10, "count=" + std::to_string(rrd.count()) +
                                    " (legacy file, no first_: scan must reconstruct first_=191, "
                                    "matching what saveToFile would write for a wrapped ring)");
  EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "191", "readFromArray(0)=\"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
  EXPECT_MSG(rrdItemStr(rrd.readFromArray(9)) == "200", "readFromArray(9)=\"" + rrdItemStr(rrd.readFromArray(9)) + "\"");

  std::filesystem::remove(fn);
}

// Legacy file, interval_ == 0, NOT wrapped (span < dbSize).
// This is where scan is strictly required: formula would give
// last_ - dbSize + 1 = 4001, hiding the real first_ = 5000 and inflating
// count() to 1000. Scan must walk down from last_ until the first empty
// physical slot and stop.
//
// Physical db layout (dbSize=1000, one record at position 5000):
//   db[0]="5000", db[1..999]=empty
//   first_=5000, last_=5000
void test_rrd_legacy_file_interval0_single_high() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-legacy-i0-single.db";
  std::filesystem::remove(fn);

  DataArrayList db;
  db.resize(1000);
  db[5000 % 1000] = DataArray("x");
  writeLegacyRrdFile(fn, 5000, db);

  RrdT rrd(1000, 0, 0, fn);  // interval_ == 0 -> scan branch
  EXPECT_MSG(rrd.lastIndex() == 5000, "lastIndex=" + std::to_string(rrd.lastIndex()));
  EXPECT_MSG(rrd.count() == 1, "count=" + std::to_string(rrd.count()) + " (legacy scan must find first_=5000; formula would inflate to 1000)");
  EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "x", "readFromArray(0)=\"" + rrdItemStr(rrd.readFromArray(0)) + "\"");

  std::filesystem::remove(fn);
}

// Legacy file, interval_ > 0, wrapped. This path has no scan (interval_ > 0
// uses the formula), and for a wrapped ring the formula is exact:
//   first_ = last_ - dbSize + 1 = 200 - 10 + 1 = 191
// Pins the formula fallback for pre-first_ time-based Rrd files.
//
// Note: legacy interval_ > 0 files that were written UNWRAPPED will still
// reload with a wrong first_ (formula understates); this is a documented
// limitation of the fallback, not a regression. New files always carry
// first_, so the limitation only affects pre-upgrade archives.
void test_rrd_legacy_file_interval_positive_wrapped() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-legacy-i1-wrap.db";
  std::filesystem::remove(fn);

  DataArrayList db;
  db.resize(10);
  for (uint64_t p = 191; p <= 200; ++p) db[p % 10] = DataArray(std::to_string(p));
  writeLegacyRrdFile(fn, 200, db);

  RrdT rrd(10, 1, 0, fn);  // interval_ > 0 -> formula fallback
  EXPECT_MSG(rrd.lastIndex() == 200, "lastIndex=" + std::to_string(rrd.lastIndex()));
  EXPECT_MSG(rrd.count() == 10, "count=" + std::to_string(rrd.count()) +
                                    " (legacy file, no first_: interval_>0 fallback uses formula "
                                    "last_-dbSize+1=191 for the wrapped ring)");
  EXPECT_MSG(rrdItemStr(rrd.readFromArray(0)) == "191", "readFromArray(0)=\"" + rrdItemStr(rrd.readFromArray(0)) + "\"");
  EXPECT_MSG(rrdItemStr(rrd.readFromArray(9)) == "200", "readFromArray(9)=\"" + rrdItemStr(rrd.readFromArray(9)) + "\"");

  std::filesystem::remove(fn);
}

// Regression: concurrent Rrd::append() and Rrd::save() -> saveToFile()
// (both same-thread and cross-thread invoke paths).
// Without thread_->lockGuard() around DataStream serialization in saveToFile(),
// TSan flags a data race between append() mutating dataBase/last_ and
// saveToFile() reading them.
void test_rrd_concurrent_append_and_save() {
  const std::string fn = "/tmp/AsyncFw-test-rrd-concurrent-save.db";
  std::filesystem::remove(fn);

  Thread rrdThread("rrd-save-race");
  rrdThread.start();

  std::unique_ptr<Rrd> rrd;
  rrdThread.invoke([&]() { rrd = std::make_unique<Rrd>(64, fn); }, true);
  EXPECT_MSG(rrd != nullptr, "Rrd allocation failed");
  if (!rrd) return;

  std::atomic<bool> stop {false};
  std::atomic<uint64_t> appended {0};

  // 1. Writer thread continuously appends records (acquires rrdThread.lockGuard())
  std::thread writer([&]() {
    uint64_t counter = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      rrd->append(DataArray("payload-" + std::to_string(++counter)));
      appended.store(counter, std::memory_order_relaxed);
    }
  });

  // Ensure writer started producing records
  EXPECT(wait_for([&]() { return appended.load(std::memory_order_relaxed) > 0; }));

  // 2. Cross-thread save(): enters thread_->invoke([this, fn]() { saveToFile(fn); }, true)
  for (int i = 0; i < 100; ++i) { rrd->save(); }

  // 3. Same-thread save(): enters saveToFile(fn) directly on rrdThread
  rrdThread.invoke([&]() {
    for (int i = 0; i < 100; ++i) { rrd->save(); }
  }, true);

  stop.store(true, std::memory_order_relaxed);
  writer.join();

  // Final save & reload check to verify archive integrity
  rrd->save();
  const uint64_t expectedLast = rrd->lastIndex();
  const uint32_t expectedCount = rrd->count();

  rrdThread.invoke([&]() { rrd.reset(); }, true);
  rrdThread.quit();
  rrdThread.waitFinished();

  {
    Rrd reloaded(64, fn);
    EXPECT_MSG(reloaded.lastIndex() == expectedLast, "reloaded lastIndex=" + std::to_string(reloaded.lastIndex()) + " (expected " + std::to_string(expectedLast) + ")");
    EXPECT_MSG(reloaded.count() == expectedCount, "reloaded count=" + std::to_string(reloaded.count()) + " (expected " + std::to_string(expectedCount) + ")");
  }

  std::filesystem::remove(fn);
}

// ============================================================================
// Group F. MainThread::exit(int) signal safety
// ============================================================================
//
// MainThread::exec() resets code_ to 0 on entry, and exit(int) uses CAS
// (0 -> code) so that:
//   - only the first successful write per exec() cycle changes code_,
//   - only the winning write wakes the loop via eventfd (failed CAS does
//     not reach eventfd_write),
//   - a new exec() cycle is isolated from the previous cycle's state.
//
// Covered paths:
//   1. exit(int) from a signal handler delivered on Main (raise).
//   2. exit(int) from a signal handler delivered on a worker (pthread_kill).
//      This is the cross-thread case where code_ is written by the worker
//      and read by Main — the std::atomic<int> requirement.
//   3. re-exec after a previous exit(int) picks up the new code, not the
//      stale one from the previous exec() cycle.
//   4. concurrent exit(int) spam from a worker while Main leaves exec().
//      Only the first spam write wins; further writes hit CAS-failure and
//      do NOT wake the loop again. Contract: exec() returns a positive
//      code, and the next exec() is not polluted by stale eventfd.
//
// Fundamental race window (not a bug, documented in MainThread.h):
//   A signal arriving AFTER the final code_.load() inside exec() is not
//   seen by that exec(). That's why test 4 asserts ret > 0, not an exact
//   value.
//
// Ordering constraints:
//   Group F MUST come after Group C (FileSystemWatcher) so the event loop
//   is clean when FileSystemWatcher schedules its 1500 ms timers. Group F
//   MAY leave code_ non-zero; any future exec() resets it.
//
// Behavioral note (documented in MainThread::exit):
//   exit(int) called BEFORE exec() with code != 0 is silently overwritten
//   by the reset in exec(). Call exit() from within the running loop
//   (invoke / Timer) if you need a non-zero code to survive.

#ifdef EXIT_ON_UNIX_SIGNAL

void exit_signal_handler(int signo) { MainThread::exit(100 + signo); }

bool install_exit_signal_handler(int signo) {
  struct sigaction sa {};
  sa.sa_handler = &exit_signal_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  return ::sigaction(signo, &sa, nullptr) == 0;
}

// exit(int) called from the Main thread via a synchronous signal.
// raise() in a Timer callback delivers SIGUSR1 to Main; the handler runs
// inline on Main and calls exit(100 + SIGUSR1); exec() returns that code.
void test_exit_signal_from_main() {
  Timer::single(10, []() { ::raise(SIGUSR1); });
  int ret = MainThread::exec();
  EXPECT_MSG(ret == 100 + SIGUSR1, "exec() returned " + std::to_string(ret) + " (expected " + std::to_string(100 + SIGUSR1) + ")");
}

void test_exit_signal_from_worker() {
  Thread worker("SignalSender");

  // Subscribe BEFORE start(): AbstractThread::start() waits until the
  // new thread calls makeCurrent() (publishing its thread-local AsyncFw
  // context and changing the state to Started). The worker then enters
  // exec(), which calls startedEvent() and emits started(); that emission
  // can happen before start() returns. Subscribing afterward can miss the
  // first (and only) emit — workerTid would stay 0 forever.
  std::atomic<std::uintptr_t> workerTid {0};
  FunctionConnectionGuard g = worker.started.connect([&workerTid]() { workerTid.store(reinterpret_cast<std::uintptr_t>(::pthread_self())); });

  worker.start();
  while (workerTid.load() == 0) std::this_thread::yield();

  Timer::single(10, [&workerTid]() { ::pthread_kill(reinterpret_cast<pthread_t>(workerTid.load()), SIGUSR2); });
  int ret = MainThread::exec();
  EXPECT_MSG(ret == 100 + SIGUSR2, "exec() returned " + std::to_string(ret) + " (expected " + std::to_string(100 + SIGUSR2) + ")");
}

// Re-exec with a specific code after a previous exec() cycle.
// Verifies that:
//   - exec() resets code_ to 0 on entry (Test 2 left it at 112),
//   - the new exit(7) CAS(0 -> 7) wins and its code is returned,
//   - no stale eventfd wakeup from a prior cycle short-circuits the poll.
void test_exit_signal_reexec_with_code() {
  Timer::single(10, []() { MainThread::exit(7); });
  int ret = MainThread::exec();
  EXPECT_MSG(ret == 7, "exec() returned " + std::to_string(ret) + " (expected 7)");
}

// Concurrent exit(int) spam from a worker while Main leaves exec().
//
// MainThread::exit(int) has two steps: CAS(0 -> K) on code_, then a wakeup.
// All racing callers execute the wakeup; only the first CAS winner fixes
// code_, so exec() returns the first writer's value. Extra wakeups coalesce
// in the eventfd counter — one eventfd_read drains the whole counter, so
// each exec() cycle runs at most one exit-task invocation even under heavy
// spam.
//
// Contract pinned here: exec() returns a positive code (the CAS winner)
// and does not crash under concurrent exit() calls. Exact write counts on
// eventfd are implementation-defined.
void test_exit_signal_spam() {
  std::atomic<bool> stop {false};
  std::atomic<int> lastWritten {0};

  Thread spam("ExitSpammer");
  spam.start();

  // Запускаем цикл spam ПОСЛЕ того, как exec сбросит code_ и войдёт в цикл.
  // Если spam успеет до code_.store(0) в exec, значение победителя CAS
  // молча затирается сбросом — это задокументированное поведение
  // MainThread::exit ("exit() called BEFORE exec() is silently overwritten").
  // Планирование через Timer гарантирует, что exec уже выполнил свой сброс.
  Timer::single(10, [&]() {
    spam.invoke([&]() {
      for (int i = 1; !stop.load(); ++i) {
        MainThread::exit(i);
        lastWritten.store(i);
        std::this_thread::yield();
      }
    });
  });

  int ret = MainThread::exec();
  stop = true;
  spam.invoke([]() {}, true);  // барьер: spam вышел из своего цикла

  EXPECT_MSG(ret > 0, "exec() returned non-positive code " + std::to_string(ret));
  lsNotice() << "test_exit_signal_spam: ret=" << ret << " lastWritten=" << lastWritten.load() << " (ret is the winning CAS value; lastWritten is the last spam iteration)";
}

#endif  // EXIT_ON_UNIX_SIGNAL

// ============================================================================
// WebSocket roundtrip
// ============================================================================
//
// Exercises HttpServer's switchingProtocols() / webSocketReceived /
// webSocketSend path together with HttpSocket's client-side
// webSocketUpgrade() / webSocketConnected / webSocketSend / webSocketReceived.
//
// Placement: uses MainThread::exec() (HttpServer + HttpSocket both run
// on Main). MUST run before test_exit_signal_spam (Group F): spam leaves
// mt_.eventfd_ with pending writes, and a later exec() would exit on the
// first poll without processing anything.

void test_websocket_roundtrip() {
  HttpServer http;
  std::atomic<int> serverHandshake {0};
  std::atomic<int> serverReceived {0};
  std::atomic<int> clientHandshake {0};
  std::atomic<int> clientEcho {0};
  std::string echoBody;

  http.addRoute("/ws", HttpServer::Request::Method::Get, [&serverHandshake](const HttpServer::Request &req) {
    if (req.switchingProtocols()) ++serverHandshake;
    else lsError() << "upgrade failed";
  });
  http.webSocketReceived.connect([&http, &serverReceived](const HttpSocket *socket, const DataArray &msg, bool bin) {
    ++serverReceived;
    http.webSocketSend(socket, DataArray(std::string("echo:") + std::string(msg.begin(), msg.end())), bin);
  });

  if (!http.listen(18080)) {
    EXPECT_MSG(false, "listen(18080) failed");
    return;
  }

  HttpSocket *client = HttpSocket::create();
  FunctionConnectionGuardList guards;

  guards += client->stateChanged.connect<AbstractFunctionConnector::Connection::Direct>([client](AbstractSocket::State state) {
    if (state == AbstractSocket::State::Active) {
      if (!client->webSocketUpgrade("/ws", "localhost")) lsError() << "webSocketUpgrade failed";
    } else if (state == AbstractSocket::State::Unconnected) {
      if (client->error() != AbstractSocket::None && client->error() != AbstractSocket::Closed) { lsError() << "HttpSocket:" << client->errorString(); }
      client->destroy();
    }
  });
  guards += client->webSocketConnected.connect<AbstractFunctionConnector::Connection::Direct>([client, &clientHandshake]() {
    ++clientHandshake;
    if (!client->webSocketSend(DataArray("ping"))) lsError() << "webSocketSend failed";
  });
  guards += client->webSocketReceived.connect<AbstractFunctionConnector::Connection::Direct>([client, &clientEcho, &echoBody](const DataArray &msg, bool) {
    echoBody.assign(msg.begin(), msg.end());
    ++clientEcho;
    client->disconnect();
    MainThread::exit(0);
  });

  // Cancel-able timeout (no timer leak after exec returns).
  int timeoutId = AbstractThread::current()->appendTimerTask(3000, [client]() {
    lsError() << "WebSocket test timeout";
    client->close();
    MainThread::exit(1);
  });

  client->connect("127.0.0.1", 18080);
  int ret = MainThread::exec();
  AbstractThread::current()->removeTimer(timeoutId);
  guards.clear();

  EXPECT_MSG(ret == 0, "exec() returned " + std::to_string(ret));
  EXPECT_MSG(serverHandshake.load() == 1, "serverHandshake=" + std::to_string(serverHandshake.load()));
  EXPECT_MSG(serverReceived.load() == 1, "serverReceived=" + std::to_string(serverReceived.load()));
  EXPECT_MSG(clientHandshake.load() == 1, "clientHandshake=" + std::to_string(clientHandshake.load()));
  EXPECT_MSG(clientEcho.load() == 1, "clientEcho=" + std::to_string(clientEcho.load()));
  EXPECT_MSG(echoBody == "echo:ping", "echoBody='" + echoBody + "'");
}

// ============================================================================
// Keep-alive: Content-Length: 0 followed by chunked on the SAME connection.
//
// Verifies two independent fixes:
//
//   1. Fix 3.2: contentLength_ must be reset to npos in clearReceived().
//      Without it, the chunked response on the same keep-alive connection
//      is parsed through the content-length path (contentLength_ = 0 left
//      over from the previous response). That hits "unexpected data after
//      body" in HttpSocket::readEvent, disconnects before invoking
//      received(), and the test times out waiting for phase 2.
//
//   2. Response::destroy() lifecycle in the raw-write pattern. HttpServer's
//      Response does not support Transfer-Encoding: chunked — header()
//      always emits Content-Length. The documented escape hatch for chunked
//      is to bypass send(), write raw bytes via socket(), then call
//      destroy() explicitly. Under ASan+LSan, forgetting destroy() shows as
//      a 136-byte direct leak of HttpServer::Response.
//
// Port 18085 avoids collision with test_websocket_roundtrip (18080) and
// test_listen_rebind_after_close (18080).
// ============================================================================
void test_http_keepalive_empty_then_chunked() {
  HttpServer server;

  server.addRoute("/empty", HttpServer::Request::Method::Get, [](const HttpServer::Request &req) {
    req.response()->setStatusCode(HttpServer::Response::StatusCode::Ok);
    req.response()->send();  // Content-Length: 0
  });

  // Raw chunked write: bypass Response::send(), must call destroy() explicitly.
  server.addRoute("/chunked", HttpServer::Request::Method::Get, [](const HttpServer::Request &req) {
    req.response()->socket()->write(
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n0\r\n\r\n");
    req.response()->destroy();  // required for raw-write pattern
  });

  EXPECT_MSG(server.listen(18085), "listen(18085) failed");

  HttpSocket *client = HttpSocket::create();
  std::atomic<int> phase {0};
  std::atomic<int> phase1Bytes {0};
  std::atomic<int> phase2Bytes {0};
  std::string phase2Body;
  std::atomic<bool> gotBoth {false};

  FunctionConnectionGuardList guards;

  guards += client->stateChanged.connect([&](AbstractSocket::State s) {
    if (s != AbstractSocket::State::Active) return;
    if (phase.load() == 0) {
      HttpSocket::Request req(HttpSocket::Request::Method::Get, "/empty");
      req.addHeaderItem("Host: x");
      req.send(client);
      phase.store(1);
    }
  });

  guards += client->received.connect([&](const DataArray &da) {
    HttpSocket::Response resp(da);
    EXPECT(!resp.fail());
    EXPECT(resp.statusCode() == HttpSocket::Response::StatusCode::Ok);
    const int p = phase.load();
    if (p == 1) {
      phase1Bytes.store(static_cast<int>(da.size()));
      // Same connection, second request. Without fix 3.2 the chunked
      // response below hits "unexpected data after body" and disconnects
      // before invoking received() again -> timeout.
      HttpSocket::Request req(HttpSocket::Request::Method::Get, "/chunked");
      req.addHeaderItem("Host: x");
      req.send(client);
      phase.store(2);
    } else if (p == 2) {
      phase2Bytes.store(static_cast<int>(da.size()));
      auto body = resp.content();
      phase2Body.assign(body.begin(), body.end());
      gotBoth.store(true);
      client->disconnect();
      MainThread::exit();
    }
  });

  Timer::single(3000, []() { MainThread::exit(1); });
  client->connect("127.0.0.1", 18085);

  int ret = MainThread::exec();
  guards.clear();

  EXPECT_MSG(ret == 0, "exec() returned " + std::to_string(ret) + " (expected 0; timeout or early disconnect)");
  EXPECT_MSG(gotBoth.load(), "did not receive both responses");
  EXPECT_MSG(phase1Bytes.load() > 0, "phase 1 (Content-Length: 0) got " + std::to_string(phase1Bytes.load()) + " bytes (expected > 0 header bytes)");
  EXPECT_MSG(phase2Bytes.load() > 0, "phase 2 (chunked) got " + std::to_string(phase2Bytes.load()) + " bytes (expected header + body)");
  EXPECT_MSG(phase2Body == "hello", "chunked body = '" + phase2Body +
                                        "' (expected 'hello') — "
                                        "contentLength_ was not reset after Content-Length: 0 "
                                        "in the previous response (fix 3.2 regression)");
}

// Regression: with ENABLE_IO_URING (IO_URING_WAIT), close() ->
// removePollDescriptor() used to queue an ASYNC cancel
// (io_uring_prep_cancel). The listener's poll_add was still pending in the
// kernel, so close(fd) in AbstractSocket::close() dropped only the
// userspace reference — the kernel kept the file alive via the pending
// poll — and a subsequent bind() on the same port failed with EADDRINUSE.
//
// The fix replaces the async cancel with io_uring_register_sync_cancel(),
// which blocks until the pending poll is actually cancelled and the kernel
// drops its file reference, so the port is free by the time
// removePollDescriptor() returns.
//
// The test must submit the poll_add SQE to the kernel BEFORE close().
// Otherwise the SQE is still in the SQ and no kernel op holds the fd —
// the bug simply cannot reproduce. That is why each cycle runs exec()
// for a few milliseconds before destroying the server.
void test_listen_rebind_after_close() {
  constexpr uint16_t kPort = 18080;
  constexpr int kCycles = 3;

  for (int cycle = 0; cycle < kCycles; ++cycle) {
    // ---- Phase 1: listen + exec so the poll is kernel-side ---------
    {
      std::atomic<bool> listenOk {false};
      {
        HttpServer server;
        Timer::single(5, [&]() {
          listenOk = server.listen(kPort);
          // ~20ms is plenty for exec() to enter its wait path at least
          // once, which is where io_uring_sq_ready()/io_uring_submit()
          // actually pushes the listener's poll_add SQE to the kernel.
          Timer::single(20, [&]() {
#ifdef IO_URING_ASYNC_CANCEL
            server.close();
            lsWarning() << LogStream::Color::Red << "ENABLED IO_URING_ASYNC_CANCEL";
#endif
            MainThread::exit();
          });
        });
        MainThread::exec();
        EXPECT_MSG(listenOk.load(), "cycle " + std::to_string(cycle) + ": first listen(" + std::to_string(kPort) + ") failed");
        if (!listenOk.load()) return;
        // ~HttpServer runs here: close() -> removePollDescriptor() with
        // the listener's poll still pending in the kernel. This is the
        // exact call that the fix made synchronous.
      }
    }

    // ---- Phase 2: immediate re-listen, NO exec() in between --------
    // Before the fix, bind(kPort) returns EADDRINUSE here because the
    // kernel is still holding the socket file via the pending poll.
    {
      HttpServer server;
      const bool reListenOk = server.listen(kPort);
      EXPECT_MSG(reListenOk, "cycle " + std::to_string(cycle) + ": re-listen(" + std::to_string(kPort) +
                                 ") failed — port not freed after close "
                                 "(io_uring cancel not synchronous)");
      if (!reListenOk) return;
      // ~HttpServer closes the listener at end of block.
    }
  }
}

// ============================================================================
// Group G. MulticastDns — goodbye handling
// ============================================================================
//
// Contract: a goodbye packet (SRV record with TTL=0) is reported via
// hostChanged with host.port == 0, NOT as hostRemoved. The host stays in
// the internal table marked unavailable (port == 0), allowing subscribers
// (e.g. a UI host table that greys out the row while keeping it visible).
// Actual removal fires only when the host's expire timestamp elapses or on
// stopQuerier().
//
// Scenario (mirrors example/MulticastDns/main.cpp):
//   1. Publish a service (startService).
//   2. Start a querier (startQuerier Multicast).
//   3. On the first hostAdded: trigger goodbye via stopService(true).
//   4. Expect hostChanged with port == 0 and no hostRemoved.
//   5. Timeout guard 5s.
//
// Isolation: unique service type + hostname, so no collision with real
// mDNS traffic on the LAN or with other AsyncFw test runs. The mDNS
// socket binds to 5353 — if a system daemon (avahi/systemd-resolved) is
// already bound, startQuerier() fails and the test reports that explicitly.
//
// Placement: uses MainThread::exec(); must run before Group F (spam),
// which leaves mt_.eventfd_ dirty and breaks subsequent exec().
void test_multicast_dns_goodbye_reports_host_changed_port_zero() {
  if (Instance<MulticastDns>::get() != nullptr) {
    lsWarning() << "MulticastDns instance already exists; goodbye test skipped";
    return;
  }

  const std::string serviceType = "AsyncFw_test_goodbye_service";
  const std::string hostName = "AsyncFw_test_goodbye_host";
  constexpr uint16_t servicePort = 18081;

  MulticastDns *mdns = Instance<MulticastDns>::create(serviceType);
  EXPECT_MSG(mdns != nullptr, "Instance<MulticastDns>::create returned nullptr");
  if (!mdns) return;

  std::atomic<int> addedCount {0};
  std::atomic<int> changedCount {0};
  std::atomic<int> removedCount {0};
  std::atomic<uint16_t> addedPort {0};
  std::atomic<bool> goodbyeReceived {false};

  FunctionConnectionGuardList guards;

  guards += mdns->hostAdded.connect([&, mdns](const MulticastDns::Host &host) {
    lsInfo() << host.port << changedCount.load();
    if (addedCount.fetch_add(1) == 0) {
      addedPort = host.port;
      // Trigger a goodbye on the mDNS instance's own thread (Main here).
      // stopService() default sends the goodbye packet; the querier will
      // pick it up on the next poll iteration, delivering hostChanged
      // with port == 0.
      Thread::current()->invoke([mdns]() { mdns->stopService(); });
    }
  });

  guards += mdns->hostChanged.connect([&](const MulticastDns::Host &host) {
    ++changedCount;
    lsInfo() << host.port << changedCount.load();
    if (host.port == 0) {
      goodbyeReceived = true;
      MainThread::exit();
    }
  });

  guards += mdns->hostRemoved.connect([&](const MulticastDns::Host &host) {
    lsInfo() << host.port << changedCount.load();
    // Not expected here: goodbye must surface as hostChanged(port=0).
    // hostRemoved fires only on expireTimeout elapsed or stopQuerier().
    ++removedCount;
    lsWarning() << "unexpected hostRemoved:" << host.name << host.port;
  });

  EXPECT_MSG(mdns->startService(hostName, "test", servicePort), "startService failed");
  EXPECT_MSG(mdns->startQuerier(MulticastDns::Multicast, 60, 60), "startQuerier failed (port 5353 taken by avahi/systemd-resolved?)");

  int timeoutId = AbstractThread::current()->appendTimerTask(5000, []() {
    lsError() << "mDNS goodbye test timeout";
    MainThread::exit(1);
  });

  int ret = MainThread::exec();
  lsNotice() << "MainThread::exec() for mdns finished";
  AbstractThread::current()->removeTimer(timeoutId);

  // Snapshot counters BEFORE cleanup: stopQuerier() fires hostRemoved for
  // every remaining host (a separate contract path), which would otherwise
  // make removedCount > 0 and mask the goodbye assertion.
  const int finalAdded = addedCount.load();
  const int finalChanged = changedCount.load();
  const int finalRemoved = removedCount.load();
  const uint16_t finalAddedPort = addedPort.load();
  const bool finalGoodbye = goodbyeReceived.load();

  guards.clear();  // detach callbacks before stopQuerier fires hostRemoved

  if (mdns->querierRunning()) mdns->stopQuerier();
  if (mdns->serviceRunning()) mdns->stopService(false);

  EXPECT_MSG(ret == 0, "exec() returned " + std::to_string(ret) + " (timeout or error)");
  EXPECT_MSG(finalAdded >= 1, "hostAdded count = " + std::to_string(finalAdded));
  EXPECT_MSG(finalAddedPort == servicePort, "hostAdded port = " + std::to_string(finalAddedPort) + " (expected " + std::to_string(servicePort) + ")");
  EXPECT_MSG(finalGoodbye, "goodbye (hostChanged with port 0) not received");
  EXPECT_MSG(finalChanged >= 1, "hostChanged count = " + std::to_string(finalChanged));
  EXPECT_MSG(finalRemoved == 0, "hostRemoved fired during goodbye — host must stay in table until expire");
}

// ============================================================================
// Group H. Static destruction order — InitPriority on AbstractThreadPool::List
// ============================================================================
//
// Regression for InitPriority(AbstractThreadPool::Private::List,
// AbstractThreadPool::Private::list, 2) in ThreadPool.cpp.
//
// list is deliberately constructed with a priority lower than the default
// (65532 vs 65535), so its destructor runs AFTER every default-priority
// static — including every ~Instance<T> that might hold a ThreadPool. That
// is the invariant that keeps ~List() from seeing a non-empty list at exit.
//
// Without InitPriority, destruction order across TUs is link-order
// dependent. If ~List() fires before ~Instance<T>:
//
//   ~List()       → delete pool    (pool freed, but Instance<T>::value
//                                   still points at it)
//   ~Instance<T>  → delete pool    (double-free / UAF)
//
// Cross-TU is essential: if the registered pool lives in the same TU as
// AbstractThreadPool::Private::list (as Instance<ThreadPool> does), source
// order already guarantees correct teardown even without InitPriority. The
// failure mode requires an Instance<T> from a DIFFERENT TU — exactly the
// example/misc/main.cpp pattern replicated here.
//
// The holder is intentionally NOT destroyed in the test body. The ordering
// invariant is exercised by process teardown itself. Under ASAN the
// double-free aborts the process (non-zero exit code); without ASAN the
// outcome depends on link order, so the only runtime assertion below is a
// sanity check that the pool actually reached the static list — if it did
// not, the test would pass trivially.
//
// If this test starts crashing at exit after a refactor, the first place
// to look is ThreadPool.cpp — InitPriority MUST NOT be removed.
struct StaticOrderPoolHolder {
  ThreadPool *pool = nullptr;
  StaticOrderPoolHolder() : pool(new ThreadPool("StaticOrderProbe")) {}
  ~StaticOrderPoolHolder() {
    pool->quit();
    delete pool;
  }
  static inline AsyncFw::Instance<StaticOrderPoolHolder> instance_;
};

void test_static_destruction_order() {
  auto *h = Instance<StaticOrderPoolHolder>::create();
  EXPECT_MSG(h != nullptr, "Instance<StaticOrderPoolHolder>::create() returned nullptr");
  EXPECT_MSG(h && h->pool != nullptr, "StaticOrderPoolHolder::pool is null");
  EXPECT_MSG(ThreadPool::pools()->size() >= 1,
             "pool was not registered in AbstractThreadPool::pools() — "
             "the test would pass trivially without a registered pool");
  // Intentionally NOT destroyed here: the holder must stay alive until
  // process exit so the ordering invariant between ~List() and ~Instance<T>
  // is actually exercised.
}

}  // namespace

// ============================================================================
// main
// ============================================================================

int main(int, char **) {
  lsNotice() << "set log output";
  LogStream::setCompleted(&log_output);

  // ThreadPool must live on a dedicated thread whose exec() is running for
  // the entire test run: pool workers use sync-invoke into the pool owner,
  // and coInvoke depends on it as the default offload target.
  Thread poolOwner("pool-owner");
  poolOwner.start();
  poolOwner.invoke([]() { Instance<ThreadPool>::create("MainTestsPool"); }, true);

  // --- Group A: ThreadPool --------------------------------------------
  test_threadpool_getthread_with_log_on_owner();
  lsNotice() << "restore log output after ~Log";
  LogStream::setCompleted(&log_output);
  test_threadpool_destroy_from_own_task();
  test_threadpool_concurrent_getthread_and_invoke();
  test_threadpool_quit_drains_accepted_tasks();
  test_threadpool_shutdown_with_concurrent_submission();
  test_threadpool_repeated_create_destroy();

  // --- Group B: Coroutine — basics ------------------------------------
  test_coroutine_basic_suspend_resume();
  test_coroutine_wait_blocks_until_done();
  test_coroutine_coInvoke_returns_value();
  test_coroutine_coInvoke_void();

  // --- Group D: Coroutine — TST ---------------------------------------
  // Runs before FileSystemWatcher: no MainThread::exec() involved, so it
  // is independent of the "Main loop must run last" constraint.
  test_coroutine_coInvoke_pool_lvalue_tst();
  test_coroutine_coInvoke_pool_xvalue_tst();
  test_coroutine_coInvoke_thread_lvalue_tst();
  test_coroutine_coInvoke_thread_xvalue_tst();
  test_coroutine_coInvoke_returns_tst();
  test_coroutine_coInvoke_lambda_capture_tst();

  // --- Group E: Rrd ---------------------------------------------------
  test_rrd_sequential_append();
  test_rrd_sequential_wrap();
  test_rrd_clear();
  test_rrd_append_explicit_index_auto_mode();
  test_rrd_append_auto_index_matches_rrdclient();
  test_rrd_append_explicit_index_with_interval();
  test_rrd_read_clamp_to_first();
  test_rrd_file_roundtrip_contiguous();
  test_rrd_file_roundtrip_sparse_time_based();
  test_rrd_readonly_load_contiguous();
  test_rrd_file_roundtrip_sparse_offset();
  test_rrd_file_roundtrip_first_equals_dbsize();
  test_rrd_first_persisted_sparse();
  test_rrd_reload_empty();
  test_rrd_reload_single_at_one();
  test_rrd_reload_single_at_high();
  test_rrd_first_persisted_unwrapped();
  test_rrd_interval_zero_sparse_start();
  test_rrd_legacy_file_interval0_wrapped();
  test_rrd_legacy_file_interval0_single_high();
  test_rrd_legacy_file_interval_positive_wrapped();
  test_rrd_concurrent_append_and_save();

  // --- Group G: MainThread re-exec ------------------------------------
  // Must run BEFORE Group F (exit-signal), which leaves mt_.eventfd_ with
  // pending writes and would short-circuit the next exec() on the first
  // poll. Can safely run before or after FileSystemWatcher (Group C): both
  // exit via MainThread::exit() and leave no pending eventfd writes.
#ifndef _WIN32
  test_mainthread_reexec();
#endif

#if !defined(_WIN32) || defined(USE_QAPPLICATION)
  // --- Group C: FileSystemWatcher -------------------------------------
  // Runs on MainThread::exec(). Must be last because MainThread::exit()
  // permanently finishes Main's event loop.
  test_filesystemwatcher_recreate_in_debounce_window();
  test_filesystemwatcher_scenarios();
  test_filesystemwatcher_wildcard();
  test_filesystemwatcher_exact_missing_no_spurious_notify();
  test_filesystemwatcher_exact_missing_changed();
  test_filesystemwatcher_exact_recreate_cycle();
  test_filesystemwatcher_exact_and_wildcard();
#endif

  // --- io_uring listen rebind (regression) ----------------------------
  // Must come before test_exit_signal_spam (Group F), which leaves the
  // main thread's eventfd counter dirty and breaks subsequent exec().
  test_listen_rebind_after_close();

  // --- HTTP keep-alive: Content-Length: 0 -> chunked ------------------
  test_http_keepalive_empty_then_chunked();

  // --- WebSocket roundtrip --------------------------------------------
  // Uses MainThread::exec(). MUST be before Group F: spam leaves
  // mt_.eventfd_ with pending writes, breaking subsequent exec().
  test_websocket_roundtrip();

  // --- MulticastDns goodbye -> hostChanged(port=0) --------------------
  // Uses MainThread::exec(), must come before Group F (spam).
  test_multicast_dns_goodbye_reports_host_changed_port_zero();

  // --- Group F: MainThread::exit(int) signal safety -------------------
  // Runs AFTER Group C so FileSystemWatcher's timers/inotify events are
  // handled while the event loop is still pristine.
#ifdef EXIT_ON_UNIX_SIGNAL
  {
    bool ok = install_exit_signal_handler(SIGUSR1) && install_exit_signal_handler(SIGUSR2);
    if (ok) {
      test_exit_signal_from_main();
      test_exit_signal_from_worker();
      test_exit_signal_reexec_with_code();
      test_exit_signal_spam();
    } else {
      lsWarning() << "Group F (exit-signal): cannot install SIGUSR1/SIGUSR2, skipped";
    }
  }
#else
  lsNotice() << "Group F (exit-signal): skipped on this platform (no POSIX signals)";
#endif

  // --- Group H: static destruction ordering ---------------------------
  // Must run last: the probe pool has to be alive at process teardown so
  // ~List() vs ~Instance<StaticOrderPoolHolder> ordering is exercised.
  test_static_destruction_order();

  // --- Cleanup --------------------------------------------------------
  // Stop workers on their own thread so any pending sync-invokes from the
  // pool are served before we tear it down.
  poolOwner.invoke([]() { Instance<ThreadPool>::destroy(); }, true);

  // --- Report ---------------------------------------------------------
  if (g_failed.load()) {
    lsError() << LogStream::Color::Red << "main: " << g_failed.load() << '/' << g_total.load() << " checks failed";
    return 1;
  }
  lsNotice() << "main: " << g_total.load() << " checks passed";
  return 0;
}
