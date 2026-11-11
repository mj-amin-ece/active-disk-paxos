#pragma once

#include "net/address/rdma_address.h"
#include "net/header/base-header.h"
#include "utils/types.h"

#include <infiniband/verbs.h>

/*
 * The global routing header (layer 2, net): the 40 bytes an InfiniBand or RoCE fabric prepends to a datagram that
 * crossed a multicast group or a subnet (`struct ibv_grh`). The wrapper reads the source and destination GIDs out of
 * it. The RDMA backend meets it in front of every frame received on its multicast queue pair.
 */

namespace commpass::net {

/** The global routing header, 40 bytes: the IPv6-shaped routing fields and the two GIDs. */
class GRHeader : public Header<struct ibv_grh> {
 public:
  static constexpr std::size_t GRH_BYTES = 40;  ///< the GRH's size by the InfiniBand specification

  GRHeader() = default;

  /** A wrapper holding a copy of `header`. */
  explicit GRHeader(const struct ibv_grh &header) : Header(header) {}

  /** A wrapper holding `header`, moved in. */
  explicit GRHeader(struct ibv_grh &&header) noexcept : Header(header) {}

  GRHeader(const GRHeader &other) = default;
  GRHeader(GRHeader &&other) noexcept = default;
  GRHeader &operator=(const GRHeader &other) = default;
  GRHeader &operator=(GRHeader &&other) noexcept = default;
  ~GRHeader() = default;

  /** Every field zero. \return this header */
  GRHeader &reset();

  /** The source GID. */
  [[nodiscard]] GidAddress source() const noexcept { return GidAddress(m_header.sgid.raw); }

  /** The destination GID. */
  [[nodiscard]] GidAddress destination() const noexcept { return GidAddress(m_header.dgid.raw); }
};

// The wrapper has the struct's layout and the specification's size.
static_assert(utils::is_transparent_v<GRHeader, struct ibv_grh>);
static_assert(sizeof(GRHeader) == GRHeader::GRH_BYTES && GRHeader::size == GRHeader::GRH_BYTES);

}  // namespace commpass::net
