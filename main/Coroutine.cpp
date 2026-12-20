/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include "core/AbstractThread.h"
#include "core/LogStream.h"

#include "Coroutine.h"

using namespace AsyncFw;

struct AbstractCoroutineTask::promise_type::Private {
  AbstractCoroutineTask *task;
  AbstractThread *thread;
  AbstractThread::Waiter waiter;
  bool finished = false;
  std::exception_ptr exception;
  std::mutex mutex;
  std::coroutine_handle<> handle;
  CoroutineHandle continuation;
  std::exception_ptr *continuation_exception = nullptr;
};

AbstractCoroutineTask::AbstractCoroutineTask(promise_type *p, std::coroutine_handle<> h) : promise(p) {
  if (p) {
    p->private_.task = this;
    p->private_.handle = h;
  }
  lsTrace();
}

AbstractCoroutineTask::AbstractCoroutineTask(AbstractCoroutineTask &&other) noexcept : promise(other.promise) {
  if (promise) {
    std::lock_guard<std::mutex> lock(promise->private_.mutex);
    promise->private_.task = this;
    other.promise = nullptr;
  }
  lsTrace();
}

AbstractCoroutineTask::~AbstractCoroutineTask() {
  if (!promise) return;
  bool _destroy;
  {  //lock scope
    std::lock_guard<std::mutex> lock(promise->private_.mutex);
    if (!(_destroy = promise->private_.finished)) promise->private_.task = nullptr;
  }
  if (_destroy) promise->private_.handle.destroy();
  lsTrace();
}

AbstractCoroutineTask &AbstractCoroutineTask::operator=(AbstractCoroutineTask &&other) noexcept {
  if (this != &other) {
    if (promise) {
      bool _destroy;
      {  //lock scope
        std::lock_guard<std::mutex> lock(promise->private_.mutex);
        if (!(_destroy = promise->private_.finished)) promise->private_.task = nullptr;
      }
      if (_destroy) promise->private_.handle.destroy();
    }
    promise = other.promise;
    if (promise) {
      std::lock_guard<std::mutex> lock(promise->private_.mutex);
      promise->private_.task = this;
      other.promise = nullptr;
    }
  }
  return *this;
}

void AbstractCoroutineTask::wait() {
  if (!promise->private_.finished) promise->private_.waiter.wait();
  if (promise->private_.exception) std::rethrow_exception(promise->private_.exception);
}

void AbstractCoroutineTask::setContinuation(CoroutineHandle h, std::exception_ptr *e) const {
  bool done = false;
  {
    std::lock_guard<std::mutex> lock(promise->private_.mutex);
    if (promise->private_.finished) done = true;
    else {
      promise->private_.continuation = h;
      promise->private_.continuation_exception = e;
    }
  }
  if (done) {
    *e = promise->private_.exception;
    h.resume();
  }
}

AbstractCoroutineTask::promise_type::promise_type() : private_(*new Private) {
  private_.thread = AbstractThread::current();
  lsTrace();
}

AbstractCoroutineTask::promise_type::~promise_type() {
  delete &private_;
  lsTrace();
}

std::suspend_never AbstractCoroutineTask::promise_type::initial_suspend() noexcept { return {}; }

std::suspend_always AbstractCoroutineTask::promise_type::final_suspend() noexcept {
  CoroutineHandle _h;
  bool _destroy;
  {  //lock scope
    std::lock_guard<std::mutex> lock(private_.mutex);
    private_.finished = true;
    _destroy = !private_.task;
    _h = private_.continuation;
    if (private_.continuation_exception) *private_.continuation_exception = private_.exception;
  }
  if (private_.waiter.waiting()) private_.waiter.complete();
  if (_h) _h.promise().resume_queued();
  if (_destroy) private_.thread->invoke([h = private_.handle]() { h.destroy(); });
  return {};
}

void AbstractCoroutineTask::promise_type::unhandled_exception() {
  private_.exception = std::current_exception();
  lsTrace();
}

void AbstractCoroutineTask::promise_type::resume_queued() {
  private_.thread->invoke([h = private_.handle]() { h.resume(); });
}
