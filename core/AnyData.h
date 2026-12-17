/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file AnyData.h @brief The AnyData class. */

#include <any>
#include <concepts>

namespace AsyncFw {
/** @struct AbstractUniqueAny AnyData.h <AsyncFw/AnyData> @brief Abstract polymorphic base interface for type-erased values stored in UniqueAny. */
struct AbstractUniqueAny {
  virtual ~AbstractUniqueAny() = default;
  virtual const std::type_info &type() const noexcept = 0;
};

/** @class UniqueAny AnyData.h <AsyncFw/AnyData> @brief A move-only type-erased value container managing an AbstractUniqueAny instance, supporting both copyable and move-only types. */
class UniqueAny {
public:
  UniqueAny(AbstractUniqueAny * = nullptr) noexcept;
  UniqueAny(UniqueAny &&) noexcept;
  UniqueAny &operator=(UniqueAny &&) noexcept;
  ~UniqueAny();

  UniqueAny(const UniqueAny &) = delete;
  UniqueAny &operator=(const UniqueAny &) = delete;

  template <typename T>
  requires(!std::same_as<std::decay_t<T>, UniqueAny> && !std::derived_from<std::decay_t<T>, AbstractUniqueAny>) UniqueAny(T &&value) : ptr_(new UniqueAnyValue<std::decay_t<T>>(std::forward<T>(value))) {}
  /** @brief Constructs a new payload of type T in place, destroying any previously held value. @tparam T The concrete type to construct. @param args Arguments forwarded to the constructor of T. @return Reference to the newly constructed value. */
  template <typename T, typename... Args>
  T &emplace(Args &&...args) {
    auto *p = new UniqueAnyValue<std::decay_t<T>>(std::forward<Args>(args)...);
    AbstractUniqueAny *_p = ptr_;
    ptr_ = p;
    delete _p;
    return p->value;
  }
  /** @brief Type-safely extracts a reference to the stored value without transferring ownership. @tparam T The expected concrete type of the stored payload. @return Reference to the managed value of type T. @note Throws std::bad_cast if empty or if T does not match the stored type. */
  template <typename T>
  T &cast() const {
    if (!ptr_ || ptr_->type() != typeid(std::remove_cvref_t<T>)) throw std::bad_cast {};
    return static_cast<UniqueAnyValue<std::remove_cvref_t<T>> *>(ptr_)->value;
  }
  /** @brief Moves the stored value out of the container and resets it to empty. @tparam T The expected concrete type of the stored payload. @return The extracted value of type T. @note Throws std::bad_cast if empty or if T does not match the stored type (leaving the container unchanged). */
  template <typename T>
  std::remove_cvref_t<T> take() {
    std::remove_cvref_t<T> result = std::move(cast<std::remove_cvref_t<T>>());
    reset();
    return result;
  }

  /** @brief Destroys the contained value, if any, leaving the container empty. */
  void reset() noexcept;
  /** @brief Checks whether the container currently holds a value. @return True if a value is stored, false otherwise. */
  bool has_value() const noexcept { return ptr_ != nullptr; }
  /** @brief Returns the std::type_info of the contained value, or typeid(void) if empty. */
  const std::type_info &type() const noexcept { return ptr_ ? ptr_->type() : typeid(void); }

private:
  template <typename T>
  struct UniqueAnyValue final : AbstractUniqueAny {
    T value;
    template <typename... Args>
    UniqueAnyValue(Args &&...args) : value(std::forward<Args>(args)...) {}
    const std::type_info &type() const noexcept override { return typeid(T); }
  };
  AbstractUniqueAny *ptr_;
};

namespace internal {
/** @struct AnyData AnyData.h <AsyncFw/AnyData> @brief Base template for generic, type-safe data container wrappers parameterized by the underlying Storage type (std::any or UniqueAny).
@details Serves as a lightweight polymorphic data attachment layer. It allows high-level framework components (such as asynchronous sockets or compiler-generated coroutine promises) to store, transport, and retrieve arbitrary user context or state data without modifying underlying class hierarchies. */
template <typename Storage>
struct AnyData {
  /** @brief Type-safely extracts and returns a reference to the stored data value (for std::any storage). @tparam T The expected concrete type of the stored data payload. @return Reference to the managed data object of type T.
  @note Throws std::bad_any_cast if the requested type T does not match the actual stored type. */
  template <typename T>
  T &data() const requires std::same_as<Storage, std::any> {
    return std::any_cast<T &>(data_);
  }
  /** @brief Type-safely extracts and returns a reference to the stored data value (for UniqueAny storage). @tparam T The expected concrete type of the stored data payload. @return Reference to the managed data object of type T.
  @note Throws std::bad_cast if empty or if the requested type T does not match the actual stored type. */
  template <typename T>
  T &data() const requires std::same_as<Storage, UniqueAny> {
    return data_.template cast<T>();
  }
  /** @brief Moves the stored value out of the container and resets it to empty. @tparam T The expected concrete type of the stored data payload. @return The extracted data object of type T. @note Throws std::bad_any_cast (for std::any) or std::bad_cast (for UniqueAny) if empty or if T does not match the stored type. */
  template <typename T>
  std::remove_cvref_t<T> takeData() const requires std::same_as<Storage, std::any> {
    std::remove_cvref_t<T> result = std::move(std::any_cast<std::remove_cvref_t<T> &>(data_));
    data_.reset();
    return result;
  }
  template <typename T>
  std::remove_cvref_t<T> takeData() const requires std::same_as<Storage, UniqueAny> {
    return data_.template take<T>();
  }

  AnyData() = default;
  /** @brief Constructs an AnyData storage shell with a copy of an initial type-safe payload. */
  AnyData(const Storage &data) requires std::copy_constructible<Storage> : data_(data) {}
  /** @brief Constructs an AnyData storage shell by moving an initial type-safe payload. */
  AnyData(Storage &&data) noexcept : data_(std::move(data)) {}

  /** @brief Retrieves a mutable reference to the underlying raw storage container. */
  Storage &data() const noexcept { return data_; }
  /** @brief Overwrites or assigns a copy of a new type-safe payload inside the storage box. */
  void setData(const Storage &data) const requires std::copyable<Storage> { data_ = data; }
  /** @brief Move-assigns a new type-safe payload inside the storage box without copying the contained value. */
  void setData(Storage &&data) const noexcept { data_ = std::move(data); }
  /** @brief Checks if the container currently holds no data payload values. */
  bool empty() const { return !data_.has_value(); }

protected:
  mutable Storage data_;  ///< Storage container for holding type-safe variables on the fly. Mutable data is independent of the constness of the owning object.
};
}  // namespace internal

/** @struct AnyData AnyData.h <AsyncFw/AnyData> @brief A generic, type-safe copyable data container block wrapper utilizing std::any.
@details Serves as a lightweight polymorphic data attachment layer for components that require copy semantics. */
struct AnyData : internal::AnyData<std::any> {
  using internal::AnyData<std::any>::AnyData;
  AnyData(const std::any &data = {}) : internal::AnyData<std::any>(data) {}
};
/** @struct UniqueAnyData AnyData.h <AsyncFw/AnyData> @brief A generic, type-safe move-only data container block wrapper utilizing UniqueAny.
@details Serves as a lightweight polymorphic data attachment layer for non-copyable components supporting move-only payloads such as std::unique_ptr. */
struct UniqueAnyData : internal::AnyData<UniqueAny> {
  using internal::AnyData<UniqueAny>::AnyData;
};
}  // namespace AsyncFw
