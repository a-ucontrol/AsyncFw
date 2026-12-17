/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include "AnyData.h"

using namespace AsyncFw;

UniqueAny::UniqueAny(AbstractUniqueAny *ptr) noexcept : ptr_(ptr) {}

UniqueAny::UniqueAny(UniqueAny &&other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }

UniqueAny::~UniqueAny() { delete ptr_; }

UniqueAny &UniqueAny::operator=(UniqueAny &&other) noexcept {
  if (this != &other) {
    AbstractUniqueAny *_p = ptr_;
    ptr_ = other.ptr_;
    other.ptr_ = nullptr;
    delete _p;
  }
  return *this;
}

void UniqueAny::reset() noexcept {
  AbstractUniqueAny *_p = ptr_;
  ptr_ = nullptr;
  delete _p;
}
