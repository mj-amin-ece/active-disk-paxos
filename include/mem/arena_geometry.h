#pragma once

#include <cstddef>
#include <string>

/*
 * The geometry of the arena (layer 1, mem): the slot size and the three pool sizes as one value every backend reads
 * from `Options::arena`. Its defaults are defined here, and the arena's constants are named from them.
 * The stride is the cache-line multiple above the slot. RDMA's landing layout is this geometry on every node, so
 * the discovery record carries it and a mismatch is named field by field.
 */

namespace commpass::mem {

/** The default size of a slot in bytes: the standard Ethernet MTU, so a slot holds one frame of it. */
inline constexpr std::size_t DEFAULT_SLOT_BYTES = 1500;

/** The default size of the receive pool, in slots: the slots incoming frames are received into. */
inline constexpr std::size_t DEFAULT_RECEIVE_SLOTS = 4096;

/** The default size of the send pool, in slots: a packet from `create_packet` holds one until its send completes. */
inline constexpr std::size_t DEFAULT_SEND_SLOTS = 2048;

/** The default size of the landing pool, in slots: the passive slots a peer's one-sided write lands in. */
inline constexpr std::size_t DEFAULT_LANDING_SLOTS = 16;

/** The slot size and the three pools of a `BufferedArena`, each with its default. */
struct ArenaGeometry {
  /** The bytes of a slot, the largest frame it holds: UDP and AF_XDP refuse one above the interface's MTU, RDMA's
   * unicast takes any (the HCA segments). */
  std::size_t slot_bytes{DEFAULT_SLOT_BYTES};

  /** The slots of the receive pool, which incoming frames are received into. */
  std::size_t receive_slots{DEFAULT_RECEIVE_SLOTS};

  /** The slots of the send pool, one per packet between `create_packet` and its send's completion. */
  std::size_t send_slots{DEFAULT_SEND_SLOTS};

  /** The slots of the landing pool, the passive slots a peer writes into. */
  std::size_t landing_slots{DEFAULT_LANDING_SLOTS};

  bool operator==(const ArenaGeometry &) const = default;
};

/** The alignment of a slot's start, in bytes: one cache line. */
inline constexpr std::size_t SLOT_ALIGNMENT = 64;

/** The slot's stride: `slot_bytes` rounded up to the cache line (1500 -> 1536, 4096 -> 4096). */
constexpr std::size_t stride_of(std::size_t slot_bytes) noexcept {
  return ((slot_bytes + SLOT_ALIGNMENT - 1) / SLOT_ALIGNMENT) * SLOT_ALIGNMENT;
}

/** The fields of `remote` that differ from `local`, named with both values ("slot_bytes 1500 here, 4096 there; ..."),
 * or empty. */
inline std::string mismatch(const ArenaGeometry &local, const ArenaGeometry &remote) {
  std::string out;
  const auto field = [&out](const char *name, std::size_t here, std::size_t there) {
    if (here == there) {
      return;
    }
    if (!out.empty()) {
      out += "; ";
    }
    out += std::string(name) + " " + std::to_string(here) + " here, " + std::to_string(there) + " there";
  };
  field("slot_bytes", local.slot_bytes, remote.slot_bytes);
  field("receive_slots", local.receive_slots, remote.receive_slots);
  field("send_slots", local.send_slots, remote.send_slots);
  field("landing_slots", local.landing_slots, remote.landing_slots);
  return out;
}

}  // namespace commpass::mem
