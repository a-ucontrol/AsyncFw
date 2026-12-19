/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

//! [snippet]
#include <AsyncFw/MainThread>
#include <AsyncFw/Coroutine>
#include <AsyncFw/Timer>
#include <AsyncFw/LogStream>

using namespace AsyncFw;

// Asynchronous leaf operation returning a value after a delay
CoroutineTask<int> fetchValue(int delayMs, int value) {
  co_await coTimeout(delayMs);
  co_return value;
}

// Asynchronous leaf operation that fails with an exception
CoroutineTask<int> fetchBroken() {
  co_await coTimeout(10);
  throw std::runtime_error("remote service unavailable");
  co_return 0;
}

// Intermediate coroutine combining results from two nested coroutines
CoroutineTask<int> fetchSum(int a, int b) {
  int va = co_await fetchValue(15, a);
  int vb = co_await fetchValue(25, b);
  co_return va + vb;
}

// Root coroutine orchestrating nested tasks and handling errors
CoroutineTask<int> run() {
  int total = co_await fetchSum(10, 32);
  logInfo() << "Result:" << total;

  try {
    (void)co_await fetchBroken();
  } catch (const std::exception &e) { logWarning() << "Caught error:" << e.what(); }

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
