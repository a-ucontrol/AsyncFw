#include <atomic>
#include <AsyncFw/MainThread>
#include <AsyncFw/ThreadPool>
#include <AsyncFw/Coroutine>
#include <AsyncFw/LogStream>

using namespace AsyncFw;

struct Probe {
  static inline std::atomic<int> copies {0};
  static inline std::atomic<int> moves {0};
  static inline std::atomic<int> live {0};

  int val = 0;

  Probe(int v = 0) : val(v) { ++live; }
  Probe(const Probe &o) : val(o.val) {
    ++live;
    ++copies;
  }
  Probe(Probe &&o) noexcept : val(o.val) {
    o.val = -1;
    ++live;
    ++moves;
  }
  Probe &operator=(const Probe &o) {
    val = o.val;
    ++copies;
    return *this;
  }
  Probe &operator=(Probe &&o) noexcept {
    if (this != &o) {
      val = o.val;
      o.val = -1;
      ++moves;
    }
    return *this;
  }
  ~Probe() { --live; }

  static void reset() {
    copies = 0;
    moves = 0;
  }
};

int main(int, char **) {
  Instance<ThreadPool>::create("MiscPool");

  Thread driver("ProbeDriver");
  driver.start();

  driver.invoke([]() {
    // 1. CoroutineTask<>::deferred с lvalue аргументом
    {
      auto makeTask = [](Probe p) -> CoroutineTask<int> { co_return p.val; };
      Probe arg {10};

      Probe::reset();
      auto d = CoroutineTask<>::deferred(makeTask, arg);
      logInfo() << "deferred(lvalue) create: copies=" << Probe::copies.load() << "moves=" << Probe::moves.load();
      // До:    copies=1, moves=1
      // После: copies=1, moves=0

      int r = d.wait();
      logInfo() << "deferred(lvalue) total:  val=" << r << "copies=" << Probe::copies.load() << "moves=" << Probe::moves.load();
    }

    // 2. CoroutineTask<>::deferred с rvalue аргументом
    {
      auto makeTask = [](Probe p) -> CoroutineTask<int> { co_return p.val; };

      Probe::reset();
      auto d = CoroutineTask<>::deferred(makeTask, Probe {20});
      logInfo() << "deferred(rvalue) create: copies=" << Probe::copies.load() << "moves=" << Probe::moves.load();
      // До:    copies=0, moves=2
      // После: copies=0, moves=1

      int r = d.wait();
      logInfo() << "deferred(rvalue) total:  val=" << r << "copies=" << Probe::copies.load() << "moves=" << Probe::moves.load();
    }

    // 3. AbstractThread::invoke с lvalue и rvalue лямбдами (асинхронный)
    {
      Thread worker("Worker");
      worker.start();

      Probe cap {30};
      auto lvalLambda = [cap]() { (void)cap.val; };

      Probe::reset();
      worker.invoke(lvalLambda);
      worker.invoke([]() {}, true);
      logInfo() << "invoke(lvalue):          copies=" << Probe::copies.load() << "moves=" << Probe::moves.load();
      // До:    copies=1, moves=1
      // После: copies=1, moves=0

      Probe::reset();
      worker.invoke([cap = Probe {40}]() { (void)cap.val; });
      worker.invoke([]() {}, true);
      logInfo() << "invoke(rvalue):          copies=" << Probe::copies.load() << "moves=" << Probe::moves.load();
      // До:    copies=0, moves=2
      // После: copies=0, moves=1

      worker.quit();
      worker.waitFinished();
    }

    // 4. ThreadPool::async(f, result) с возвратом Probe и захватом Probe
    {
      AbstractThread::Waiter waiter;
      Probe::reset();
      ThreadPool::async(
          [in = Probe {50}]() -> Probe { return Probe {in.val + 1}; },
          [&waiter, tag = Probe {60}](Probe out) {
        (void)tag.val;
        (void)out.val;
        waiter.complete();
      });
      waiter.wait();
      logInfo() << "ThreadPool::async(f, r): copies=" << Probe::copies.load() << "moves=" << Probe::moves.load();
      // До:    copies=3, moves=6
      // После: copies=0, moves=6
    }

    logNotice() << "Live probes after scope:" << Probe::live.load();
  }, true);

  driver.quit();
  driver.waitFinished();
  Instance<ThreadPool>::destroy();
  return 0;
}
