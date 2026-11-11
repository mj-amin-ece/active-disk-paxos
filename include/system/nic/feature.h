#pragma once

#include <cstdint>
#include <string_view>

/*
 * A NIC's offload feature as ethtool lists it (layer 3, system): whether the NIC has it and whether it is on,
 * with its position in ethtool's feature bitmap. `NetworkInterface` reads the list and flips a feature
 * (`ethtool -k`, `ethtool -K`); the AF_XDP backend asks for the ntuple filters through it.
 */

namespace commpass::system {
class NetworkInterface;
};

namespace commpass::system::nic {

/** Ethtool's feature bitmap is read and written in blocks of 32 bits: a feature is one bit of one block. */
inline constexpr int BITS_PER_FEATURE_BLOCK = 32;

/**
 * One NIC feature of `ethtool -k`'s list: available on the NIC or not, active or not, and its index in ethtool's
 * list. A value; `NetworkInterface` builds them and changes them on the NIC.
 * \see NetworkInterface
 */
class Feature {
  /** Only the interface builds a feature: it is what knows ethtool's list. */
  friend class ::commpass::system::NetworkInterface;

 public:
  // Which feature this is; defined under the class.
  class Type;

  /** Where a feature sits in ethtool's bitmap: the 32-bit block and the bit within it, as a mask. */
  struct Bit {
    int block;
    std::uint32_t mask;  ///< unsigned: bit 31 of a block is a legal feature bit
  };

 private:
  bool m_active;
  bool m_available;

  /** The feature's index in ethtool's list: its bit in the bitmap (\see bit). */
  int m_index;

  /** Built by the interface from ethtool's reply. */
  Feature(bool active, bool available, int ethtool_index);

 public:
  /** A feature is built from ethtool's list, never empty. */
  Feature() = delete;
  ~Feature() = default;

  /** Whether the feature is on. */
  [[nodiscard]] bool active() const noexcept;

  /** Record that the feature is on or off: the in-memory value, after `NetworkInterface::set_feature` changed the NIC.
   */
  void set_active(bool active) noexcept;

  /** Whether the NIC has the feature at all. */
  [[nodiscard]] bool available() const noexcept;

  /** The feature's index in ethtool's list. */
  [[nodiscard]] int index() const noexcept;

  /** The feature's block and bit mask in ethtool's bitmap: index / 32 and 1 << (index % 32). */
  [[nodiscard]] Bit bit() const noexcept;
};

/**
 * The feature types the library names: one per feature it reads or sets. A new feature is a new enumerator and
 * its ethtool name in `to_string`.
 */
class Feature::Type {
 public:
  enum Value : std::uint32_t {
    /** The ntuple (flow steering) filters: what AF_XDP uses to steer the process's port to one queue. */
    NTUPLE_FILTERS
  };

 private:
  const Value m_value{};

 public:
  Type() = default;

  /** Not explicit: a `Value` is a `Type`. */
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor,misc-explicit-constructor): the conversion is the point
  constexpr Type(Value value) : m_value(value) {}

  constexpr explicit operator Value() const noexcept { return m_value; }

  explicit operator bool() const = delete;

  constexpr bool operator==(const Type &other) const noexcept = default;

  /** The feature's name in ethtool's list ("rx-ntuple-filter"). \throws `LogicError` (`internal`) when the value is no
   * type. */
  [[nodiscard]] std::string_view to_string() const;
};

}  // namespace commpass::system::nic
