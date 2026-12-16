/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <AsyncFw/MainThread>
#include <AsyncFw/ThreadPool>
#include <AsyncFw/Coroutine>
#include <AsyncFw/LogStream>

AsyncFw::CoroutineTask<> task() {
  AsyncFw::CoroutineAwait<void> await([](AsyncFw::CoroutineHandle h) {
    AsyncFw::ThreadPool::async([]() {
      logInfo() << "task: run in thread" << AsyncFw::AbstractThread::current()->name();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }, [h]() {
      logInfo() << "task: resume in thread" << AsyncFw::AbstractThread::current()->name();
      h.resume();
    });
  });
  co_await await;
  logNotice() << "task: resumed in thread" << AsyncFw::AbstractThread::current()->name();
}

int main(int, char **) {
  AsyncFw::Instance<AsyncFw::ThreadPool>::create("CoroutineExamplePool");

  task();

  auto coro_task([]() -> AsyncFw::CoroutineTask<> {
    AsyncFw::CoroutineAwait<void> await([](AsyncFw::CoroutineHandle h) {
      AsyncFw::ThreadPool::async([]() {
        logInfo() << "coro_task: run in thread" << AsyncFw::AbstractThread::current()->name();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
      }, [h]() {
        logInfo() << "coro_task: resume in thread" << AsyncFw::AbstractThread::current()->name();
        h.resume();
      });
    });
    co_await await;
    logNotice() << "coro_task: resumed in thread" << AsyncFw::AbstractThread::current()->name();
    AsyncFw::MainThread::exit(0);
  });

  coro_task();

  logNotice() << "Start Application";

  int ret = AsyncFw::MainThread::exec();

  logNotice() << "End Application";
  return ret;
}
