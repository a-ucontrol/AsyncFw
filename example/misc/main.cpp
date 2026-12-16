// Структура цепочек в этом примере:
//
//   rootTask                                 (корень, уровень 1)
//     ├── successfulChain                    (уровень 2)
//     │     ├── combine(10, 20)              (уровень 3)
//     │     │     ├── fetchDelayed(20, 10)   -> 10   (лист, уровень 4)
//     │     │     └── fetchDelayed(30, 20)   -> 20
//     │     │     -> 30
//     │     └── combine(100, 200)            -> 300
//     │     -> 330
//     └── failingChain                       (уровень 2)
//           └── middleWithBug                (уровень 3)
//                 └── fetchThatThrows        -> std::runtime_error
//                 -> исключение летит в rootTask

#if 1

#include <AsyncFw/MainThread>
#include <AsyncFw/Coroutine>
#include <AsyncFw/Timer>
#include <AsyncFw/ThreadPool>
#include <AsyncFw/LogStream>

using namespace AsyncFw;

// =====================================================================
// Уровень 4 — «листья». Имитируют асинхронные операции (сеть, диск).
// =====================================================================

// Лист, возвращающий значение после задержки.
CoroutineTask<int> fetchDelayed(int delayMs, int value) {
  lsInfo() << "      [leaf] start:" << value << " (delay" << delayMs << "ms)";
  co_await coTimeout(delayMs);          // неблокирующая пауза
  lsInfo() << "      [leaf] done:" << value;
  co_return value;                      // значение пойдёт наверх, в combine()
}

// Лист, который бросает исключение.
CoroutineTask<int> fetchThatThrows() {
  co_await coTimeout(10);
  lsWarning() << "      [leaf] about to throw";
  throw std::runtime_error("leaf failure");
  co_return 0;  // недостижимо, но нужно для типа возврата
}

// =====================================================================
// Уровень 3 — «середина». Вызывает листья, комбинирует результаты.
// =====================================================================

CoroutineTask<int> combine(int a, int b) {
  lsInfo() << "    [mid] combine(" << a << ", " << b << ")";
  int va = co_await fetchDelayed(20, a);   // co_await на другой корутине
  int vb = co_await fetchDelayed(30, b);
  lsInfo() << "    [mid] -> " << va + vb;
  co_return va + vb;                       // результат пойдёт в successfulChain()
}

// «Середина» с ошибкой: вызывает лист, который бросает.
CoroutineTask<int> middleWithBug() {
  lsInfo() << "    [mid] middleWithBug: calling leaf";
  int v = co_await fetchThatThrows();      // исключение пробросится дальше наверх
  co_return v * 2;
}

// =====================================================================
// Уровень 2 — отдельные цепочки.
// =====================================================================

CoroutineTask<> successfulChain() {
  lsInfo() << "  [chain] successfulChain: begin";
  int s1 = co_await combine(10, 20);       // 30
  int s2 = co_await combine(100, 200);     // 300
  lsNotice() << "  [chain] successfulChain: total =" << s1 + s2;
}

CoroutineTask<> failingChain() {
  lsInfo() << "  [chain] failingChain: begin";
  int v = co_await middleWithBug();        // исключение долетит до rootTask
  lsInfo() << "  [chain] failingChain: got " << v;
}

// =====================================================================
// Уровень 1 — «корень». Запускает цепочки и ловит ошибки.
// =====================================================================

CoroutineTask<> rootTask() {
  lsNotice() << "[root] starting chains";

  // 1. Успешная цепочка — значения текут снизу вверх.
  co_await successfulChain();

  // 2. Цепочка с ошибкой — исключение пробрасывается через все уровни.
  try {
    co_await failingChain();
  } catch (const std::exception &e) {
    lsError() << "[root] caught exception from chain: " << e.what();
  }

  MainThread::exit(0);
}

// =====================================================================
// Точка входа.
// =====================================================================

int main(int, char **) {
  // ThreadPool нужен для coTimeout (и для coInvoke, если бы он тут был).
  Instance<ThreadPool>::create("ChainPool");

  rootTask();   // запуск корня — дальше всё работает само через co_await

  lsNotice() << "Start Application";
  return MainThread::exec();
}
  #else
int main(int, char **) {}
#endif

