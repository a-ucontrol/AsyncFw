/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <AsyncFw/Version>
#include <AsyncFw/MainThread>
#include <AsyncFw/SystemProcess>
#include <AsyncFw/Timer>
#include <AsyncFw/Log>

#define EMERGENCY_ERROR

void run_examples(bool _socket) {
  std::string app;
  AsyncFw::SystemProcess process;
  std::string err;

  bool ok = true;
  process.output.connect([](const std::string &str, bool err) { logInfo() << (err ? "[stderr]\n" : "[stdout]\n") + str; });
  process.stateChanged.connect([&ok, &process, &err, &app](AsyncFw::SystemProcess::State _s) {
    if (_s == AsyncFw::SystemProcess::Running) return;
    if (_s != AsyncFw::SystemProcess::Finished || process.exitCode()) {
      ok = false;
      err += app + "\n";
#ifdef EMERGENCY_ERROR
      logEmergency()
#else
      logAlert()
#endif
          << "========================" << "\nerror:" << app << "\n========================";
    }
  });

  app = EXAMPLES_PATH "ContainerTaskExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "CoroutineExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "CoroutineTaskExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "CoroutineDeferredTaskExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "CoroutineInvokeExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "CoroutineWaitExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "FunctionConnectorExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "ThreadInvokeExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "ThreadPoolExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "SystemProcessExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "TimerExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "ApplicationNotifier";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "InstanceExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "ListenSocketExample";
  logInfo() << "Start:" << app;
  process.start(app, {"--tst"});
  process.wait();
  app = EXAMPLES_PATH "CacheExample";
  logInfo() << "Start:" << app;
  process.start(app, {"--tst"});
  process.wait();
  app = EXAMPLES_PATH "MulticastDnsExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();

#if defined __linux__ || defined USE_QAPPLICATION
  app = EXAMPLES_PATH "FileSystemWatcherExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
#endif

#ifndef MSAN
  app = EXAMPLES_PATH "LogExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "DataArrayTcp";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "LogTcpExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "CryptorExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "SocketExample";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = EXAMPLES_PATH "HttpServerExample";
  logInfo() << "Start:" << app;
  process.start(app, {"--tst"});
  process.wait();
  app = EXAMPLES_PATH "LogHttpExample";
  logInfo() << "Start:" << app;
  process.start(app, {"--tst"});
  process.wait();

  if (_socket) {
    app = EXAMPLES_PATH "HttpSocketExample";
    logInfo() << "Start:" << app;
    process.start(app);
    process.wait();
  }
#endif

#ifdef ENABLE_TESTS
  app = TESTS_PATH "tests-core";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  #ifndef MSAN
  app = TESTS_PATH "tests-core2";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = TESTS_PATH "tests-main";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = TESTS_PATH "tests-main2";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  app = TESTS_PATH "tests-main3";
  logInfo() << "Start:" << app;
  process.start(app);
  process.wait();
  #endif
#endif

  if (!ok) {
    logAlert() << "-ERROR!-";
    logAlert() << "=ERROR!=\n" << err;
    logAlert() << "-ERROR!-";
  }

  AsyncFw::MainThread::exit(ok ? 0 : -1);
}

int main(int argc, char *argv[]) {
#ifdef USE_QAPPLICATION
  QCoreApplication app(argc, argv);
#endif

  AsyncFw::SystemProcess::exec("/bin/ls", {EXAMPLES_PATH}, [](int _r, AsyncFw::SystemProcess::State _s, const std::string &_out, const std::string &_err) {
    logNotice() << "End:" << _r << static_cast<int>(_s);
    if (!_out.empty()) logInfo() << _out;
    if (!_err.empty()) logError() << _err;
  });

  bool _socket = false;
  if (argc == 2 && std::string(argv[1]) == "--socket") _socket = true;

  AsyncFw::AbstractThread::current()->invoke([_socket]() { run_examples(_socket); });

  logNotice() << "Start Application";
  int ret = AsyncFw::MainThread::exec();
  logNotice() << "Finished Application";

  logNotice() << "Version:" << AsyncFw::Version::str();
  logNotice() << "Git:" << AsyncFw::Version::git();
  return ret;
}
