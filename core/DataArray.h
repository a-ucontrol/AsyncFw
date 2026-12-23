/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file DataArray.h @brief The DataArray, DataArrayView, DataArrayList and DataStream classes. */

#include <vector>
#include <cstdint>
#include <string>

namespace AsyncFw {
class DataArrayList;
class DataArrayView;
class LogStream;
/** @class DataArray DataArray.h <AsyncFw/DataArray> @brief The DataArray class, provides an array of bytes.
@details Implements a rich set of constructors and conversion tools to seamlessly bridge standard C++ primitives, strings, and raw memory buffers into an encapsulated binary package.
@par Example
@snippet DataArray/main.cpp snippet */
class DataArray : public std::vector<uint8_t> {
public:
  /** @brief Compresses the provided data view using the framework's default compression algorithm. @param v The source binary data view to compress. @return A new compressed DataArray container. */
  static DataArray compress(const DataArrayView &);
  /** @brief Uncompresses the provided compressed data view back to its original raw form. @param v The compressed binary data view. @return A new decompressed DataArray container. */
  static DataArray uncompress(const DataArrayView &);
  using std::vector<uint8_t>::vector;
  /** @brief Constructs a single-byte array containing the provided character or byte. */
  template <typename T>
  requires(std::same_as<std::remove_cvref_t<T>, char> || std::same_as<std::remove_cvref_t<T>, unsigned char>) DataArray(T c) : std::vector<uint8_t>(1, static_cast<uint8_t>(c)) {}
  /** @brief Constructs a byte array from a standard string instance. */
  DataArray(const std::string &);
  /** @brief Constructs a byte array from a null-terminated C-style string. */
  DataArray(const char *);
  /** @brief Constructs a byte array by copying raw bytes from a DataArrayView (including string literals, std::string, and std::string_view). */
  DataArray(const DataArrayView &);
  /** @brief Constructs a byte array by copying raw values from a signed character vector. */
  DataArray(const std::vector<char> &);
  /** @brief Constructs a byte array by copying raw values from an unsigned character vector. */
  DataArray(const std::vector<uint8_t> &);
  /** @brief Constructs a byte array by moving raw values from an unsigned character vector. */
  DataArray(std::vector<uint8_t> &&) noexcept;
  /** @brief Creates a lightweight, non-allocating view slicing a sub-region of this byte array. @param i The starting index of the slice. Defaults to 0. @param j The length of the slice. If 0, captures everything up to the end of the array. @return A read-only DataArrayView mapping the selected range. */
  const DataArrayView view(std::size_t = 0, std::size_t = 0) const;
  /** @brief Appends the contents of an rvalue DataArray to this array. */
  template <typename T>
  requires std::same_as<T, DataArray> DataArray &operator+=(T &&v) {
    if (empty() && !v.empty()) *this = std::move(v);
    else insert(end(), v.begin(), v.end());
    return *this;
  }
  /** @brief Concatenates this lvalue array and an rvalue DataArray, reusing the rvalue buffer if this array is empty. */
  template <typename T>
  requires std::same_as<T, DataArray> DataArray operator+(T &&v) const & {
    if (empty()) return std::move(v);
    return *this + v.view();
  }
  /** @brief Concatenates this rvalue array and an rvalue DataArray in place without extra allocations. */
  template <typename T>
  requires std::same_as<T, DataArray> DataArray operator+(T &&v) && {
    *this += std::move(v);
    return std::move(*this);
  }
  /** @brief Appends the contents of a data view directly to the end of this array. */
  DataArray &operator+=(const DataArrayView &);
  /** @brief Concatenates this array and a data view, returning a combined copy. */
  DataArray operator+(const DataArrayView &) const &;
  /** @brief Concatenates this rvalue array and a data view in place. */
  DataArray operator+(const DataArrayView &) &&;
  /** @brief Appends a single character/byte to the end of this array. */
  DataArray &operator+=(const char);
  /** @brief Concatenates this array and a single character/byte, returning a combined copy. */
  DataArray operator+(const char) const &;
  /** @brief Concatenates this rvalue array and a single character/byte in place. */
  DataArray operator+(const char) &&;
};
/** @class DataArrayView DataArray.h <AsyncFw/DataArray> @brief A lightweight, non-allocating string-like descriptor pointing to a contiguous block of binary data.
@details Inherits from std::string_view. Used to pass references to chunks of external memory safely without triggering expensive deep copies.
@par Example
@snippet DataArray/main.cpp snippet */
class DataArrayView : public std::string_view {
public:
  using std::string_view::string_view;
  /** @brief Universal perfect-forwarding constructor proxying arguments directly to the underlying std::string_view. */
  template <typename... Args>
  requires(std::constructible_from<std::string_view, Args...>) DataArrayView(Args &&...args) : std::string_view(std::forward<Args>(args)...) {}
  /** @brief Constructs a data view pointing to an explicit raw memory address with a specific size. */
  DataArrayView(const uint8_t *, std::size_t);
  /** @brief Constructs a data view mapping the entire memory buffer of an existing DataArray. */
  DataArrayView(const DataArray &);
  /** @brief Constructs a data view mapping the entire memory buffer of an unsigned character vector. */
  DataArrayView(const std::vector<uint8_t> &);
  /** @brief Splices the viewed binary stream into a tokenized list using a specific delimiter character. @param c The dividing boundary byte/character. @return A newly constructed list container holding independent slices. */
  DataArrayList split(const char) const;
};
/** @class DataArrayList DataArray.h <AsyncFw/DataArray> @brief A specialized container aggregating multiple DataArray instances.
@par Example
@snippet DataArray/main.cpp snippet */
class DataArrayList : public std::vector<DataArray> {
public:
  using std::vector<DataArray>::vector;
  /** @brief Flattens and concatenates all elements in this list into a single unified array, separated by a glue character. @param c The spacer byte inserted between adjacent items. @return A newly allocated, merged DataArray container. */
  DataArray join(const char) const;
};
/** @class DataStream DataArray.h <AsyncFw/DataArray> @brief A fast, compact binary serialization stream.
@details Supports stream operators (<< and >>) to easily encode and decode primitives, strings, and byte arrays into packed, tightly structured binary payloads using optimized variable-length length prefixes.
@note This class explicitly blocks copying and moving.
@par Example
@snippet DataArray/main.cpp snippet */
class DataStream {
public:
  /** @brief Constructs a write-only serialization stream building an internal data container from scratch. */
  DataStream();
  /** @brief Constructs a read-only deserialization stream operating directly on top of an existing immutable byte array. */
  DataStream(const DataArray &);
  DataStream(const DataStream &) = delete;
  ~DataStream();

  /** @brief Serialization & Deserialization Operators
  @{ */
  DataStream &operator<<(int8_t);
  DataStream &operator>>(int8_t &);
  DataStream &operator<<(uint8_t);
  DataStream &operator>>(uint8_t &);
  DataStream &operator<<(int16_t);
  DataStream &operator>>(int16_t &);
  DataStream &operator<<(uint16_t);
  DataStream &operator>>(uint16_t &);
  DataStream &operator<<(int32_t);
  DataStream &operator>>(int32_t &);
  DataStream &operator<<(uint32_t);
  DataStream &operator>>(uint32_t &);
  DataStream &operator<<(int64_t);
  DataStream &operator>>(int64_t &);
  DataStream &operator<<(uint64_t);
  DataStream &operator>>(uint64_t &);
  DataStream &operator<<(float);
  DataStream &operator>>(float &);
  DataStream &operator<<(double);
  DataStream &operator>>(double &);
  DataStream &operator<<(const std::string &);
  DataStream &operator>>(std::string &);
  DataStream &operator<<(const DataArrayView &);
  DataStream &operator<<(const DataArray &);
  DataStream &operator>>(DataArray &);
  DataStream &operator<<(const DataArrayList &);
  DataStream &operator>>(DataArrayList &);
  /** @} */

  /** @brief Retrieves a reference to the active cumulative raw byte array built by the stream. @return Immutable reference to the binary buffer. */
  const DataArray &array() const;
  /** @brief Checks if the stream pipeline encountered a boundary check failure, bad memory, or malformed data packets. @return True if an operation failed or the stream is corrupted. */
  bool fail() const;
  /** @brief Checks if the stream position has reached (or passed) the end of the buffer. @return True if position at end of the buffer.
  @note After a read failure pos is not advanced, so end() may be false on a failed stream. Always check fail() separately. */
  bool end() const;

private:
  struct Private;
  Private &private_;
};
LogStream &operator<<(LogStream &, const DataArray &);
LogStream &operator<<(LogStream &, const DataArrayView &);
LogStream &operator<<(LogStream &, const DataArrayList &);
LogStream &operator<<(LogStream &, const DataStream &);
}  // namespace AsyncFw
