#pragma once

#include "backends/backend.h"
#include "mem/buffer.h"
#include "meta/payload_tag.h"
#include "net/header/frame_header.h"
#include "net/packet.h"
#include "net/position.h"

#include <cstddef>

/*
 * The remote-memory capability (layer 7, backends): the passive slots of the arena's landing area. A peer writes
 * into one with a one-sided write and this node pulls from one with a one-sided read, nothing of the remote CPU
 * involved. A backend that has one returns it from `Backend::remote_memory()`; RDMA does.
 */

namespace commpass::backends {

/**
 * The passive slots: one-sided writes into a peer's landing area, one-sided reads out of it, and the local slots
 * where both land. A reader polls a slot, since nothing signals a write. `Commpass::remote_memory()` returns the
 * object or throws `ConfigError` (`plane-unsupported`).
 */
class RemoteMemory {
 public:
  virtual ~RemoteMemory() = default;

  /** How many landing slots every node has (the arena's). */
  [[nodiscard]] virtual std::size_t slots() const noexcept = 0;

  /**
   * One slot of the local landing area: where a peer's `write` lands and where this node's `read` pulls into. The
   * slot's bytes as they are now.
   * \param slot the index of the slot in the landing area.
   * \throws `LogicError` (`out-of-range`) when `slot` is past `slots()`.
   */
  [[nodiscard]] virtual mem::ViewBuffer buffer(std::size_t slot) const = 0;

  /**
   * Write the packet into slot `slot` of the peer's landing area with a one-sided write: the peer's CPU is not
   * involved and nothing notifies it (it polls the slot). The packet must be of the correct size (>= headers size),
   * and the payload must already be present.
   * \param peer The position of the peer whose landing area is written (the backend resolves its address from the
   * cluster).
   * \param slot The index of the slot in the peer's landing area.
   * \param packet The packet to be written.
   * \throws `LogicError` (`unknown-position`) when `peer` is self or past the cluster's size.
   * \throws `LogicError` (`foreign-buffer`) when `packet` did not come from this backend.
   */
  virtual void write(net::Position peer, std::size_t slot, net::Packet<mem::ViewBuffer> &packet) = 0;

  /**
   * Pulls `length` bytes out of slot `remote_slot` of the peer's landing area into slot `local_slot` of the local
   * one, with a one-sided read. The remote CPU is not involved: its NIC serves the data. The call blocks until the
   * data has landed; the result is in `buffer(local_slot)`. It mirrors `write`. A one-sided write costs the writer
   * one network operation per update, and a one-sided read costs the reader one round trip per check.
   * \throws `EnvironmentError` (`peer-unreachable`) when the read fails.
   * \throws `LogicError` (`nested-wait`) when called from inside a completion handler.
   */
  virtual void read(net::Position peer, std::size_t remote_slot, std::size_t local_slot, std::size_t length) = 0;

  /**
   * Write an object into slot `slot` of the peer's landing area with a one-sided write. A packet is built for it in
   * the transport's memory, tagged with the object's type, the object copied into the payload and the packet
   * written. `copy` copies the object into the packet; assignment by default.
   * \throws `LogicError` (`unknown-position`) when `peer` is self or past the cluster's size, before any slot is taken.
   * \see write
   */
  template<Sendable T>
  void write(net::Position peer, std::size_t slot, T &data,
             const Backend::CopyFunction<T> &copy = Backend::copy_into<T>) {
    auto packet = packet_for(peer, sizeof(T));
    net::frame_header(packet).set_tag(meta::tag_of<T>());
    copy(packet.get_body<T>(), data);
    write(peer, slot, packet);
  }

 protected:
  /**
   * Create a packet of the transport's memory for a one-sided write to `peer`: the backend's
   * `create_packet(peer, payload_bytes)` after its `require_peer`.
   * \throws `LogicError` (`unknown-position`) when `peer` is self or a position the cluster does not have.
   */
  virtual net::Packet<mem::ViewBuffer> packet_for(net::Position peer, std::size_t payload_bytes) = 0;
};

}  // namespace commpass::backends
