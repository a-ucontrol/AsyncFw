/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <AsyncFw/MainThread>
#include <AsyncFw/LogStream>

int main(int, char **) {
  AsyncFw::AbstractThread *_mainThread = AsyncFw::AbstractThread::current();
  AsyncFw::Thread thread1("T1");
  AsyncFw::Thread thread2("T2");

  thread1.start();
  thread2.start();

  thread1.invoke([&thread2, _mainThread]() {
    logInfo() << "run in thread" << AsyncFw::AbstractThread::current()->name();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    thread2.invoke([_mainThread]() {
      logInfo() << "run in thread" << AsyncFw::AbstractThread::current()->name();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));

      _mainThread->invoke([]() {
        logInfo() << "run in thread" << AsyncFw::AbstractThread::current()->name();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        logInfo() << "exit application";
        AsyncFw::MainThread::exit(0);
      });
    });
  });

  logNotice() << "Start Application";

  int ret = AsyncFw::MainThread::exec();

  logNotice() << "End Application";
  return ret;
}
