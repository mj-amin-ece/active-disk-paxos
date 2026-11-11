#pragma once

#include "meta/payload_tag.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

/*
 * The register messages' wire shape (layer 8, runtime): the value-size cap, the register id as the hash of the
 * name, the nine message kinds and the pinned 24-byte header. Every register frame carries the header after the frame
 * header.
 */

namespace commpass::registers {

/**
 * Maximum register value size in bytes. It fits every backend's per-message budget with the 24-byte header in
 * front. The arena slots are 1500 bytes; on AF_XDP a 1500-byte link MTU leaves about 1458 bytes of payload after
 * the Ethernet, IP and UDP headers. The UMEM frames themselves are 4096 bytes, so the MTU is the binding limit, not
 * the frame. The registers never use multicast, so the multicast cap (the port's MTU less the GRH and the frame header)
 * does not apply.
 */
inline constexpr std::size_t MAX_VALUE_SIZE = 1024;

/**
 * The id of a register on the wire: the 16-bit hash of its name. Two nodes that created their registers in
 * different orders still pair the same register, and no bootstrap exchange of the register list is needed. Two
 * names with one hash are refused at `create_register`.
 */
[[nodiscard]] constexpr std::uint16_t register_id(std::string_view name) noexcept {
  return meta::fnv16(name);
}

/** The kinds of a register message (three request/reply pairs, the replica's refusal, and the liveness probe with its
 * answer). */
enum class MsgType : std::uint8_t {
  READ = 1,        ///< send me the slot bytes
  READ_REPLY = 2,  ///< the slot bytes
  WRITE = 3,       ///< overwrite the slot bytes
  WRITE_ACK = 4,   ///< written (or replayed)
  CAS = 5,         ///< expected||desired; swap iff slot == expected
  CAS_REPLY = 6,   ///< the prior slot bytes; detail 1 iff swapped
  ERROR = 7,  ///< the replica refuses the request: its register has another size (in `detail`) or another plane under
              ///< this id
  PROBE = 8,  ///< is the replica alive? sent to a replica this engine gave up, every ceiling; no register touched
              ///< (reg_id and op_id 0)
  PROBE_ACK = 9,  ///< it is: the first one from a given-up replica takes it back
};

/** The header's pinned size on the wire: a change is a protocol change. */
inline constexpr std::size_t REGISTER_HEADER_BYTES = 24;

/**
 * The frame tag of a register message: a wire value, pinned below. A payload's tag is otherwise the hash of its
 * type's name, and a rename of the header must not move what the wire carries.
 */
inline constexpr std::uint16_t REGISTER_FRAME_TAG = 0x0058;

/** The value of `RegisterHeader::plane` for a register on the message plane. */
inline constexpr std::uint8_t MESSAGE_PLANE_BYTE = 0;

/** The value of `RegisterHeader::plane` for a register on the one-sided plane. */
inline constexpr std::uint8_t ONE_SIDED_PLANE_BYTE = 1;

/**
 * Wire header of every register message; `value_bytes` register-value bytes follow immediately after it in the same
 * packet. The frame header's tag is `REGISTER_FRAME_TAG` (`meta::tag_of<RegisterHeader>()`), so the routine table
 * hands the engine its own frames only. A version byte and a reserved byte complete the 24-byte layout.
 */
struct RegisterHeader {
  std::uint8_t version{1};  ///< the header's layout version
  std::uint8_t reserved{0};
  MsgType type{MsgType::READ};
  std::uint8_t plane{MESSAGE_PLANE_BYTE};  ///< the plane of the sender's register, `MESSAGE_PLANE_BYTE` or
                                           ///< `ONE_SIDED_PLANE_BYTE`; a replica refuses a request on another plane
  std::uint16_t reg_id{0};                 ///< \see register_id
  std::uint16_t value_bytes{0};
  std::uint64_t op_id{0};
  std::uint64_t detail{0};  ///< the per-kind word: a CAS_REPLY's swapped flag, an ERROR's register size; 0 elsewhere
} __attribute__((packed));

static_assert(sizeof(RegisterHeader) == REGISTER_HEADER_BYTES, "RegisterHeader is the pinned 24-byte wire layout");
static_assert(std::is_trivially_copyable_v<RegisterHeader>);

}  // namespace commpass::registers

/** The register header's frame tag is `REGISTER_FRAME_TAG`, whatever the type is called. */
template<>
struct commpass::meta::payload_tag<commpass::registers::RegisterHeader> {
  static constexpr std::uint16_t value = commpass::registers::REGISTER_FRAME_TAG;
};
