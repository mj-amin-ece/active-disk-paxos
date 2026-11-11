#pragma once

#include "utils/error.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <ranges>
#include <span>
#include <type_traits>

/*
 * The helpers of the binary wire format (layer 1, utils). A value type that goes on the wire says its size in its type
 * (`serialized_size`) and writes itself into a span of exactly that many bytes, most significant byte first. The
 * builder and the parser below do the byte work. Two types use them: the discovery record's wire adapter
 * (`src/system/record.cpp`) and the RDMA port (`src/net/address/rdma_address.cpp`). The packet headers under
 * `net/header/` are packed structs with their own byte-order accessors.
 */

namespace commpass::utils {

/**
 * A type that writes itself into a span of `T::serialized_size` bytes. The size is in the type, so a buffer is
 * sized at compile time and a span cannot be the wrong length. A concept over value types, with no virtual base.
 */
template<typename T>
concept Serializable = requires(const T value, std::span<std::uint8_t, T::serialized_size> out) {
  { value.serialize(out) };
};

/**
 * The base of a type serialised to exactly N bytes: its `serialized_size`, and the two protected helpers its
 * `serialize` and `deserialize` use. Nothing virtual: a value type, copied and compared as its members are.
 * \tparam N the number of bytes the type occupies on the wire
 */
template<std::size_t N>
class BinarySerializable {
 public:
  /** How many bytes the type occupies on the wire. */
  static constexpr std::size_t serialized_size = N;

 protected:
  /**
   * Appends fields to the N bytes of `output`, front to back, in network byte order. A scalar's bytes are reversed
   * on a little-endian host; a range of scalars is appended element by element.
   * \throws `LogicError` (`out-of-range`) when a field would run past the N bytes.
   */
  class BinaryBuilder {
   private:
    std::span<std::uint8_t, N> &m_output;
    std::size_t m_offset = 0;

   public:
    /** Builds into `output`, which the caller owns; the first `add` writes its first byte. */
    explicit BinaryBuilder(std::span<std::uint8_t, N> &output) : m_output(output) {}

    /** Append every element of a range of scalars (an address's bytes, a capability blob), in order. */
    template<typename T>
      requires(std::ranges::range<T> && std::is_scalar_v<std::ranges::range_value_t<T>>)
    BinaryBuilder &add(const T &field) {
      if (m_offset + field.size() > N) {
        throw LogicError(ErrorCode::OUT_OF_RANGE, "BinaryBuilder: the field runs past the serialized size");
      }
      for (const auto &element : field) {
        add(element);
      }
      return *this;
    }

    /** Append one scalar, most significant byte first. */
    template<typename T>
      requires std::is_scalar_v<T>
    BinaryBuilder &add(const T &field) {
      if (m_offset + sizeof(T) > N) {
        throw LogicError(ErrorCode::OUT_OF_RANGE, "BinaryBuilder: the field runs past the serialized size");
      }
      const auto *bytes = reinterpret_cast<const std::uint8_t *>(&field);
      if constexpr (std::endian::native == std::endian::little) {
        std::reverse_copy(bytes, bytes + sizeof(T), m_output.begin() + m_offset);
      } else {
        std::copy(bytes, bytes + sizeof(T), m_output.begin() + m_offset);
      }
      m_offset += sizeof(T);
      return *this;
    }
  };

  /**
   * Reads the fields back from the N bytes of `input`, front to back, in network byte order: the mirror of the
   * builder. \throws `LogicError` (`out-of-range`) when a read would run past the N bytes.
   */
  class BinaryParser {
   private:
    const std::span<std::uint8_t, N> &m_input;
    std::size_t m_offset = 0;

   public:
    /** Parses `input`, which the caller owns; the first `get` reads its first byte. */
    explicit BinaryParser(const std::span<std::uint8_t, N> &input) : m_input(input) {}

    /** Read one scalar, its bytes reversed back on a little-endian host. */
    template<typename T>
      requires(std::is_trivially_copyable_v<T> && !std::ranges::range<T> && std::is_scalar_v<T>)
    T get() {
      if (m_offset + sizeof(T) > N) {
        throw LogicError(ErrorCode::OUT_OF_RANGE, "BinaryParser: the read runs past the serialized size");
      }
      T field{};
      if constexpr (std::endian::native == std::endian::little) {
        std::reverse_copy(m_input.begin() + m_offset, m_input.begin() + m_offset + sizeof(T),
                          reinterpret_cast<std::uint8_t *>(&field));
      } else {
        std::copy(m_input.begin() + m_offset, m_input.begin() + m_offset + sizeof(T),
                  reinterpret_cast<std::uint8_t *>(&field));
      }
      m_offset += sizeof(T);
      return field;
    }

    /** Read a range whose size its type knows (an `std::array` of bytes): the bytes as they are. */
    template<typename T>
      requires std::ranges::sized_range<T>
    T get() {
      if (m_offset + T::size() > N) {
        throw LogicError(ErrorCode::OUT_OF_RANGE, "BinaryParser: the read runs past the serialized size");
      }
      T field;
      std::copy(m_input.begin() + m_offset, m_input.begin() + m_offset + T::size(), field.begin());
      m_offset += T::size();
      return field;
    }

    /** Read a nested value of `Size` bytes, built from its span (an address: `get<MacAddress, MacAddress::size>()`). */
    template<typename T, std::size_t Size>
    T get() {
      return T(get_span<Size>());
    }

    /** Read the next `Size` bytes as a span, for a nested type's own constructor or `deserialize`. */
    template<std::size_t Size>
    std::span<std::uint8_t, Size> get_span() {
      if (m_offset + Size > N) {
        throw LogicError(ErrorCode::OUT_OF_RANGE, "BinaryParser: the read runs past the serialized size");
      }
      const std::span<std::uint8_t, Size> span(m_input.begin() + m_offset, Size);
      m_offset += Size;
      return span;
    }
  };
};

}  // namespace commpass::utils
