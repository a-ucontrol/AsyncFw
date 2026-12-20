#include <cstring>
#include <AsyncFw/MainThread>
#include <AsyncFw/LogStream>

int main(int, char **) {
  // 1. Загрязняем кучу ненулевыми байтами (например, 0x7F),
  //    чтобы new AbstractThread::Private получил ненулевой мусор в nested
  void *poison = ::operator new(512);
  std::memset(poison, 0x7F, 512);
  ::operator delete(poison);

  // 2. Создаём и запускаем поток
  AsyncFw::Thread t("RaceTest");
  t.start();

  // 3. Поток t сейчас спит между makeCurrent() и exec().
  //    state == Started (0x02), а private_.nested ещё НЕ инициализирован (0x7F7F7F7F).
  //    Вызов quit() / stop() (в деструкторе ~Thread) гарантированно попадёт в это окно.
  t.quit();
  t.waitFinished();

  logNotice() << "Finished cleanly";
  return 0;
}
