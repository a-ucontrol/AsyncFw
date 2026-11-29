/*
Copyright (c) 2019-2026 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <algorithm>
#include "core/init_priority.hpp"
#include "core/AbstractThread.h"
#include "core/LogStream.h"
#include "Instance.h"

using namespace AsyncFw;

struct AbstractInstance::Private {
  static class List : public std::vector<AbstractInstance *> {
    friend AbstractInstance;

  public:
    void append(AbstractInstance *);
    void remove(AbstractInstance *);

  private:
    ~List();
    std::mutex mutex;
  } list;
  Private(const std::type_info &ti) : ti(ti) {}
  const std::type_info &ti;
};

InitPriority(AbstractInstance::Private::List, AbstractInstance::Private::list, 2);

void AbstractInstance::destroyValues() {
  lsTrace() << Private::list.size();
  int destroyed = 0;
  for (AbstractInstance *_i : Private::list) {
    if (_i->destroyValue()) destroyed++;
  }
  lsTrace() << LogStream::Color::DarkCyan << "destroyed:" << destroyed;
}

AbstractInstance::Private::List::~List() {
  if (!empty()) {
    lsError() << LogStream::Color::Red << "instance list not empty:" << size();
    destroyValues();
  }
  lsDebug() << LogStream::Color::DarkCyan << size();
}

void AbstractInstance::Private::List::append(AbstractInstance *_i) {
  std::lock_guard<std::mutex> lock(mutex);
  std::vector<AbstractInstance *>::iterator it = std::lower_bound(list.begin(), list.end(), _i, [](const AbstractInstance *i1, const AbstractInstance *i2) { return i1->private_.ti.before(i2->private_.ti); });
  list.insert(it, _i);
  lsTrace() << _i->private_.ti.name();
}

void AbstractInstance::Private::List::remove(AbstractInstance *_i) {
  std::lock_guard<std::mutex> lock(mutex);
  lsTrace() << _i->private_.ti.name();
  if (list.empty()) {
    lsError() << "instance list empty";
    return;
  }
  std::vector<AbstractInstance *>::iterator it = std::lower_bound(list.begin(), list.end(), _i, [](const AbstractInstance *i1, const AbstractInstance *i2) { return i1->private_.ti.before(i2->private_.ti); });
  list.erase(it);
}

AbstractInstance::AbstractInstance(const std::type_info &type) : private_(*new Private(type)) { Private::list.append(this); }

AbstractInstance::~AbstractInstance() {
  Private::list.remove(this);
  delete &private_;
}

void AbstractInstance::created() { lsDebug() << LogStream::Color::Cyan << private_.ti.name(); }

AbstractInstance *AbstractInstance::findInstance(const std::type_info &ti) {
  std::lock_guard<std::mutex> lock(Private::list.mutex);
  std::vector<AbstractInstance *>::iterator it = std::lower_bound(Private::list.begin(), Private::list.end(), ti, [](const AbstractInstance *i, const std::type_info &ti) { return i->private_.ti.before(ti); });
  return *it;
}
