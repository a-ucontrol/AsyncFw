#include <vector>
#include <string>
#include <AsyncFw/MainThread>
#include <AsyncFw/Coroutine>
#include <AsyncFw/AnyData>
#include <AsyncFw/Timer>
#include <AsyncFw/LogStream>

using namespace AsyncFw;

CoroutineTask<int> computeStep(int id, int delayMs) {
  logInfo() << "Task" << id << "started in thread" << AbstractThread::current()->name();
  int res = co_await coInvoke([id, delayMs]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    return id * 10;
  });
  logInfo() << "Task" << id << "finished with" << res;
  co_return res;
}

CoroutineTask<std::string> fetchLabel(std::string prefix) {
  co_await coTimeout(15);
  co_return prefix + "-done";
}

CoroutineTask<int> run() {
  // 1. Eagerly started CoroutineTask<int> stored directly in std::vector
  std::vector<CoroutineTask<int>> runningTasks;
  for (int i = 1; i <= 3; ++i) { runningTasks.push_back(computeStep(i, i * 10)); }

  // 2. Deferred tasks via CoroutineTask<>::deferred in std::vector<CoroutineTask<int>::Deferred>
  std::vector<CoroutineTask<int>::Deferred> deferredTasks;
  for (int i = 4; i <= 5; ++i) { deferredTasks.push_back(CoroutineTask<>::deferred(computeStep, i, 10)); }

  // 3. Heterogeneous tasks in UniqueAny (both eager and deferred)
  std::vector<UniqueAny> mixed;
  mixed.emplace_back(fetchLabel("eager"));
  mixed.emplace_back(CoroutineTask<>::deferred(fetchLabel, "lazy"));

  // Await the first batch of already running tasks
  int sum = 0;
  for (auto &t : runningTasks) { sum += co_await t; }
  logNotice() << "First batch sum:" << sum;

  // Start deferred tasks in parallel and collect their results
  for (auto &t : deferredTasks) t.start();
  for (auto &t : deferredTasks) { sum += co_await t; }

  std::string s1 = co_await mixed[0].cast<CoroutineTask<std::string>>();
  std::string s2 = co_await mixed[1].cast<CoroutineTask<std::string>::Deferred>();

  logNotice() << "Total sum:" << sum << "Labels:" << s1 << s2;
  co_return 0;
}

int main(int, char **) {
  Instance<ThreadPool>::create("MiscPool", 3);
  logNotice() << "Start Application";
  auto _t = run();
  int ret = _t.wait();
  logNotice() << "End Application" << ret;
  return ret;
}
