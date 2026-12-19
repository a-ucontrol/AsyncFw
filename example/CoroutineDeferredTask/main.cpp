/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

//! [snippet]
#include <AsyncFw/MainThread>
#include <AsyncFw/Coroutine>
#include <AsyncFw/AnyData>
#include <AsyncFw/Timer>
#include <AsyncFw/LogStream>

using namespace AsyncFw;

CoroutineTask<int> fetchNumber(int id, int delayMs) {
  co_await coTimeout(delayMs);
  co_return id * 10;
}

CoroutineTask<std::string> fetchText(std::string label) {
  co_await coTimeout(15);
  co_return label + "-ok";
}

CoroutineTask<int> run() {
  // 1. Eagerly started tasks
  std::vector<CoroutineTask<int>> eagerTasks;
  eagerTasks.push_back(fetchNumber(1, 20));
  eagerTasks.push_back(fetchNumber(2, 10));

  // 2. Deferred tasks — created without starting execution
  std::vector<CoroutineTask<int>::Deferred> deferredTasks;
  deferredTasks.push_back(CoroutineTask<>::deferred(fetchNumber, 3, 20));
  deferredTasks.push_back(CoroutineTask<>::deferred(fetchNumber, 4, 10));

  // Start all deferred tasks concurrently
  for (auto &task : deferredTasks) task.start();

  int sum = 0;
  for (auto &task : eagerTasks) sum += co_await task;
  for (auto &task : deferredTasks) sum += co_await task;
  logInfo() << "Total sum:" << sum;

  // 3. Storing heterogeneous coroutine tasks in UniqueAny
  std::vector<UniqueAny> mixed;
  mixed.emplace_back(fetchText("eager"));
  mixed.emplace_back(CoroutineTask<>::deferred(fetchText, "lazy"));

  std::string s1 = co_await mixed[0].cast<CoroutineTask<std::string>>();
  std::string s2 = co_await mixed[1].cast<CoroutineTask<std::string>::Deferred>();
  logInfo() << "Mixed results:" << s1 << s2;

  co_return 0;
}

int main(int, char **) {
  logNotice() << "Start Application";
  auto task = []() -> CoroutineTask<> {
    int ret = co_await run();
    MainThread::exit(ret);
  };
  task();
  int ret = MainThread::exec();
  logNotice() << "End Application" << ret;
  return ret;
}
//! [snippet]
