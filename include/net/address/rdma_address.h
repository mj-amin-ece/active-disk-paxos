#pragma once

#include "net/address/address.h"
#include "utils/serializable.h"

#include <cstdint>
#include <optional>
#include <span>

/*
 * The RDMA addressing (layer 2, net): the 128-bit GID, the 16-bit LID, and the port that carries them with its index.
 * The RDMA backend connects queue pairs with them, and the discovery record carries them for a node (the RDMA
 * capability blob's first 20 bytes). The verbs themselves live in `backends/rdma/`.
 */

namespace commpass::net {

/** The local identifier of an InfiniBand port: 16 bits, assigned by the subnet manager (0 on RoCE). */
using LidAddress = std::uint16_t;

/** A global identifier: the 128-bit address of an RDMA port, an IPv6-shaped value on RoCE. */
class GidAddress : public Address<16> {
 public:
  /** The all-zero GID. */
  GidAddress();

  /** The GID whose sixteen bytes are a copy of `bytes`, in network order (the order of `ibv_gid::raw`). */
  explicit GidAddress(std::span<const std::uint8_t, size> bytes);

  /** The GID copied from the sixteen bytes at `bytes` (an `ibv_gid::raw`), which must be readable. */
  explicit GidAddress(const std::uint8_t *bytes);

  /**
   * From IPv6 text ("fe80::1", `inet_pton`'s notation).
   * \throws `ConfigError` (`invalid-address`) when the text is not an IPv6 address.
   */
  explicit GidAddress(const std::string &text);

  /** The IPv6 text ("fe80::1", `inet_ntop`'s form). */
  [[nodiscard]] std::string to_string() const noexcept;

  bool operator==(const GidAddress &other) const = default;
};

/**
 * One RDMA port of a NIC as the cluster describes it: its index on the device, its LID, and its default GID
 * (none when the port advertises no GID). An immutable value; 20 bytes on the wire (`serialize`).
 */
class RdmaPort : public utils::BinarySerializable<sizeof(std::uint8_t) + sizeof(LidAddress) + sizeof(std::uint8_t)
                                                  + GidAddress::size> {
 private:
  const std::uint8_t m_port_index;
  const LidAddress m_lid;
  const std::optional<GidAddress> m_gid;
  // The GID's index in the local port's hardware GID table: `ah_attr.grh.sgid_index` when an address handle is
  // built. Local only, not serialised: each node picks its own source GID from its own table, so a peer never
  // needs ours. On a deserialised (remote) port it is meaningless and 0.
  const std::uint8_t m_gid_index = 0;

 public:
  /** A port by its index on the device, its default GID (none allowed), its LID and the GID's table index. */
  RdmaPort(int port_index, std::optional<GidAddress> gid, LidAddress lid, std::uint8_t gid_index = 0);
  RdmaPort(const RdmaPort &other) = default;
  RdmaPort(RdmaPort &&) = default;
  RdmaPort &operator=(const RdmaPort &other) = delete;
  RdmaPort &operator=(RdmaPort &&) = delete;
  ~RdmaPort() = default;

  /** The port's index on its device (`ibv_port_attr`'s numbering, from 1). */
  [[nodiscard]] int port_index() const noexcept;

  /** The default GID, or none when the port advertises no GID. */
  [[nodiscard]] const std::optional<GidAddress> &gid() const noexcept;

  /** The LID (0 on RoCE). */
  [[nodiscard]] LidAddress lid() const noexcept;

  /** The default GID's index in the local hardware GID table (`ah_attr.grh.sgid_index`); meaningful on a local port
   * only. */
  [[nodiscard]] std::uint8_t gid_index() const noexcept;

  /** A human-readable description over several lines (the port, its GID, its LID); `serialize` is the wire form. */
  [[nodiscard]] std::string to_string() const noexcept;

  /**
   * Write the wire form into `output`, 20 bytes (the first part of the discovery record's RDMA capability blob):
   * - 1 byte: the port index
   * - 2 bytes: the LID
   * - 1 byte: whether there is a default GID (1) or not (0)
   * - 16 bytes: the default GID. With no GID they stay as the caller passed them (the capability hook passes zeroes).
   */
  void serialize(std::span<std::uint8_t, serialized_size> output) const;

  /** Parse a port from its wire form (\see serialize). */
  static RdmaPort deserialize(const std::span<std::uint8_t, serialized_size> &&data);
};

}  // namespace commpass::net

template<>
struct std::hash<commpass::net::GidAddress> : std::hash<commpass::net::Address<16>> {};
