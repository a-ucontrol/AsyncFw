/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include "core/AbstractThread.h"
#include "core/LogStream.h"

#include "Coroutine.h"

using namespace AsyncFw;

struct CoroutineTask::promise_type::Private {
  CoroutineTask *task;
  AbstractThread *thread;
  AbstractThread::Waiter waiter;
  bool finished = false;
  std::exception_ptr exception;
  std::mutex mutex;
  std::coroutine_handle<promise_type> continuation;
  std::exception_ptr *continuation_exception = nullptr;
};

CoroutineTask::CoroutineTask(promise_type *p) : promise(p) {
  p->private_.task = this;
  lsTrace();
}

CoroutineTask::~CoroutineTask() {
  std::coroutine_handle<promise_type> h = std::coroutine_handle<promise_type>::from_promise(*promise);
  if (h.promise().private_.finished) h.destroy();
  else { h.promise().private_.task = nullptr; }
  lsTrace();
}

void CoroutineTask::wait() {
  if (!promise->private_.finished) promise->private_.waiter.wait();
  if (promise->private_.exception) std::rethrow_exception(promise->private_.exception);
}

CoroutineAwait<void> CoroutineTask::operator co_await() const {
  return CoroutineAwait<void>([p = promise](CoroutineHandle h, std::exception_ptr *e) {
    bool done = false;
    {
      std::lock_guard<std::mutex> lock(p->private_.mutex);
      if (p->private_.finished) done = true;
      else {
        p->private_.continuation = h;
        p->private_.continuation_exception = e;
      }
    }
    if (done) {
      *e = p->private_.exception;
      h.resume();
    }
  });
}

CoroutineTask::promise_type::promise_type() : private_(*new Private) {
  private_.thread = AbstractThread::current();
  lsTrace();
}

CoroutineTask::promise_type::~promise_type() {
  delete &private_;
  lsTrace();
}

CoroutineTask CoroutineTask::promise_type::get_return_object() { return CoroutineTask(this); }

std::suspend_never CoroutineTask::promise_type::initial_suspend() noexcept { return {}; }

std::suspend_always CoroutineTask::promise_type::final_suspend() noexcept {
  std::coroutine_handle<promise_type> _h;
  {  //lock scope
    std::lock_guard<std::mutex> lock(private_.mutex);
    private_.finished = true;
    _h = private_.continuation;
    if (private_.continuation_exception) *private_.continuation_exception = private_.exception;
  }
  if (private_.waiter.waiting()) private_.waiter.complete();
  if (_h) _h.promise().resume_queued();
  if (!private_.task) private_.thread->invoke([this]() { std::coroutine_handle<promise_type>::from_promise(*this).destroy(); });
  return {};
}

void CoroutineTask::promise_type::unhandled_exception() {
  private_.exception = std::current_exception();
  lsTrace();
}

void CoroutineTask::promise_type::resume_queued() {
  private_.thread->invoke([this]() { std::coroutine_handle<promise_type>::from_promise(*this).resume(); });
}
