#pragma once

#include "net/header/frame_header.h"
#include "system/system.h"
#include "utils/types.h"
#include "xdp/gen/function.h"
#include "xdp/gen/map.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fmt/compile.h>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

/*
 * The pieces of C every commpass program shares (layer 6, xdp). The frame filter, the tag and sender reads, the
 * state and quorum maps, the vote, the echo's address swap, the membership gate. Each is a map or a function
 * description with the arithmetic explained in the emitted C itself, since that is what the verifier's messages
 * point at. They are free functions, since each is one generated piece.
 */

namespace commpass::xdp::snippets {

/** The frame header's layout the generated C reads: the tag at bytes 2-3, the sender at bytes 4-5 (`net::FrameHeader`).
 */
inline constexpr std::size_t FRAME_TAG_OFFSET = offsetof(net::FrameHeader, tag_be);
inline constexpr std::size_t FRAME_SENDER_OFFSET = offsetof(net::FrameHeader, sender_be);

/** The bytes of a round before its bitmap: the key (8), the open flag, the done flag, the tally (one byte each). */
inline constexpr std::size_t QUORUM_ROUND_HEADER = sizeof(std::uint64_t) + 3;

/** The key's alignment, which pads the round: a mmapable array stores its values at round_up(value_size, 8) too. */
inline constexpr std::size_t QUORUM_ROUND_ALIGNMENT = sizeof(std::uint64_t);

/**
 * The bitmap bytes of a round: one bit per cluster position, at least one byte (a cluster of self alone).
 *
 * \param position_count the number of positions a voter can have (`cluster.size()`, self included).
 */
static constexpr std::size_t quorum_bitmap_bytes(std::size_t position_count) {
  // ceil(position_count / 8), and one byte for a count of zero.
  return position_count == 0 ? 1 : (position_count + utils::BITS_PER_BYTE - 1) / utils::BITS_PER_BYTE;
}

/**
 * The size of `struct quorum_round` as clang lays it out: the header, the bitmap, padded to the key's eight-byte
 * alignment. It is also the stride of the map's mmap, since a mmapable array stores its values at
 * round_up(value_size, 8). The kernel's view of the rounds and the handle's therefore agree by construction.
 */
static constexpr std::size_t quorum_round_bytes(std::size_t position_count) {
  return ((QUORUM_ROUND_HEADER + quorum_bitmap_bytes(position_count) + QUORUM_ROUND_ALIGNMENT - 1)
          / QUORUM_ROUND_ALIGNMENT)
      * QUORUM_ROUND_ALIGNMENT;
}

/**
 * The C declaration of a round, a global declaration of the quorum program (the map's value type names it):
 * `struct quorum_round { __u64 key; __u8 open; __u8 done; __u8 tally; __u8 bits[B]; };`
 */
inline std::string quorum_round_declaration(std::size_t position_count) {
  return fmt::format(R"(// One round of the kernel-side quorum: the key it holds, whether it is open
// and whether it fired, its tally, and one vote bit per cluster position.
struct quorum_round {{
  __u64 key;
  __u8 open;
  __u8 done;
  __u8 tally;
  __u8 bits[{}];
}};)",
                     quorum_bitmap_bytes(position_count));
}

/**
 * The rounds map: `rounds` entries of `struct quorum_round`, mmapable (the handle reads it). The value is sized by
 * the positions (the bitmap) and the map by the registration's rounds, never by `min_quorum`.
 *
 * The bit index `quorum_add` writes is the sender's position from the frame header (checked by `sender_is_member`),
 * in `[0, position_count)`, a quantity unrelated to `min_quorum`. Sizing the value from `min_quorum` instead would
 * let a cluster of `8 * ceil(min_quorum / 8)` peers or more emit a byte offset past the map value. The eBPF verifier
 * refuses that at load time; 9 peers behind a `min_quorum` of 2 is one such cluster.
 *
 * \param position_count the positions a voter can have.
 * \param rounds the entries of the table (the registration's `rounds`; 1 for the one-round form).
 * \return the map description.
 */
static constexpr gen::Map quorum_map(std::size_t position_count, std::size_t rounds) {
  return {.name = "quorum_map",
          .map_type = BPF_MAP_TYPE_ARRAY,
          .flags = BPF_F_MMAPABLE,
          .key_type = {"int", sizeof(int)},
          .value_type = {"struct quorum_round", quorum_round_bytes(position_count)},
          .max_entries = static_cast<std::uint32_t>(rounds)};
}

/**
 * `quorum_add(position, key)`: the vote of `position` in the round `key` names. The entry is `key % QUORUM_ROUNDS`.
 * A greater key claims it (the round reset), a smaller key is late (nothing counted), a done round takes no vote.
 * A new voter's bit is set and the tally returned; a repeat voter returns 0. The round is done when the tally
 * reaches `min_quorum`.
 *
 * \param position_count the positions a voter can have: the same count `quorum_map` was sized from, baked into the
 *        generated bounds check.
 * \param rounds the entries of the map (`QUORUM_ROUNDS`, a global declaration the builder adds).
 * \param min_quorum the distinct senders at which a round is done.
 * \return the function description.
 */
static constexpr gen::Function quorum_add_function(std::size_t position_count, std::size_t rounds,
                                                   std::size_t min_quorum) {
  return {.qualifiers = "static inline __attribute__((always_inline))",
          .return_type = "__u8",
          .name = "quorum_add",
          .parameters = "__u32 position, __u64 key",
          .body = fmt::format(R"(
    // The sender's POSITION, from the frame header: a position
    // the cluster does not have can never set a bit. Returning 0 (no vote
    // counted) keeps the caller's `tally != threshold` test true, so the
    // stranger's packet is dropped. The bound is also what proves to the
    // verifier that `block` stays inside the {0} positions the bitmap was sized for.
    if (position >= {0}) {{
      return 0;
    }}
    // The round's entry: the key modulo the table's size ({1} rounds).
    __u32 entry = key % QUORUM_ROUNDS;
    struct quorum_round *r = bpf_map_lookup_elem(&quorum_map, &entry);
    if (!r) {{
      return 0; // fail closed: -1 would come back as 255 and pass any threshold
    }}
    if (!r->open || r->key < key) {{
      // A greater key claims the entry: the round it displaces is forgotten.
      r->key = key;
      r->open = 1;
      r->done = 0;
      r->tally = 0;
      __builtin_memset(r->bits, 0, sizeof(r->bits));
    }} else if (r->key > key) {{
      return 0; // a late vote for a round a greater key displaced
    }}
    if (r->done) {{
      return 0; // the round fired: nothing more for its key
    }}
    // The voter's bit: byte position / 8 of the bitmap, bit position % 8 of that byte.
    __u32 block = position / 8;
    __u32 bit = position % 8;
    if (r->bits[block] & (1 << bit)) {{
      return 0; // this sender voted already
    }}
    r->bits[block] |= (1 << bit);
    r->tally++; // __u8 tally: wraps after 256 distinct voters, far past any supported cluster
    if (r->tally == {2}) {{
      r->done = 1;
    }}
    return r->tally; // the tally after a NEW vote: the caller fires on the threshold exactly
    )",
                              position_count, rounds, min_quorum)};
}

/**
 * The state map: one entry of `state_size` bytes, mappable, rewired to `state_map_fd` when the facade offloaded
 * the state (-1 for a map of the program's own, read by nobody).
 */
static constexpr gen::Map state_map(std::size_t state_size, int state_map_fd) {
  return {.name = "state_map",
          .map_type = BPF_MAP_TYPE_ARRAY,
          .flags = BPF_F_MMAPABLE,
          .key_type = {"int", sizeof(int)},
          .value_type = {fmt::format(FMT_COMPILE("__u8[{}]"), state_size), state_size},
          .max_entries = 1,
          .pin = false,
          .reuse_fd = state_map_fd};
}

/**
 * `swap_eth_ip_addr(data)`: turn a received frame into its echo (RETX). Swap the Ethernet and IP addresses and the
 * UDP ports: an echo between two ports goes back to the sender's. Zero the UDP checksum; the IP header's stays
 * valid, since swapping two of its fields does not change the sum. Rewrite the sender in the frame header to the
 * position of this node: the echo's sender is the echoing node, and its length is unchanged.
 * \param self_position this node's position (`cluster.self()`).
 */
static constexpr gen::Function addr_swap_function(std::uint16_t self_position) {
  return {.qualifiers = "static inline __attribute__((always_inline))",
          .return_type = "void",
          .name = "swap_eth_ip_addr",
          .parameters = "void *data",
          .body = fmt::format(R"(
struct ethhdr *eth = data;
struct iphdr *ip = (struct iphdr *)(eth + 1);
struct udphdr *udp = (struct udphdr *)(ip + 1);

__u8 tmp[ETH_ALEN];
__builtin_memcpy(tmp, eth->h_dest, ETH_ALEN);
__builtin_memcpy(eth->h_dest, eth->h_source, ETH_ALEN);
__builtin_memcpy(eth->h_source, tmp, ETH_ALEN);

__u32 saddr = ip->saddr;
ip->saddr = ip->daddr;
ip->daddr = saddr;
/* The IP header checksum stays valid: swapping two fields does not change the
   one's-complement sum. Zeroing it made every Linux IP receiver drop the echo
   (an AF_XDP receiver skips the check, which is why only it ever saw one). */

__u16 sport = udp->source;
udp->source = udp->dest;
udp->dest = sport;
udp->check = 0;

/* The frame header follows the UDP header; its sender field is at byte {} (magic, version, tag, then the
   sender): the echo names this node. */
__u8 *fh = (__u8 *)(udp + 1);
*(__be16 *)(fh + {}) = bpf_htons({});
    )",
                              FRAME_SENDER_OFFSET, FRAME_SENDER_OFFSET, self_position)};
}

/**
 * `is_commpass_frame(data_start, data_end)`: Ethernet, IPv4, UDP addressed to this process's port, then the
 * eight-byte frame header with the frame's magic and version. The port is `COMMPASS_PORT`; `CodeBuilder::filter_port`
 * defines it and adds this function. The XDP hook sees every frame on the interface, and a process's kernel-side
 * routines act only on the frames addressed to it. So co-hosted processes stay apart, and a non-default
 * `Options::port` is matched. `COMMPASS_FRAME_HDR` is the header's size, a global declaration of every generated
 * program.
 */
static constexpr gen::Function is_commpass_frame() {
  return {.qualifiers = "static inline __attribute__((always_inline))",
          .return_type = "int",
          .name = "is_commpass_frame",
          .parameters = "void *data_start, void *data_end",
          .body = fmt::format(R"(
    if (data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + COMMPASS_FRAME_HDR > data_end)
      return 0;
    if (bpf_ntohs(((struct ethhdr *)data_start)->h_proto) != ETH_P_IP)
      return 0;
    if (((struct iphdr *)(data_start + sizeof (struct ethhdr)))->protocol != IPPROTO_UDP)
      return 0;
    struct udphdr *udp = (struct udphdr *)(data_start + sizeof (struct ethhdr) + sizeof (struct iphdr));
    if (udp->dest != bpf_htons(COMMPASS_PORT))
      return 0;
    __u8 *hdr = (__u8 *)(data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr));
    if (hdr[0] != {} || hdr[1] != {})
      return 0;
    return 1;
    )",
                              static_cast<unsigned>(net::FrameHeader::MAGIC),
                              static_cast<unsigned>(net::FrameHeader::VERSION))};
}

/**
 * The tag check every kernel-side routine runs after `is_commpass_frame`: the frame header's third and fourth bytes,
 * network order, against the payload type's tag. A routine sees the frames of its type only.
 */
inline std::string tag_check(std::uint16_t tag) {
  return fmt::format(
      "// The frame header's tag (bytes {}-{}) against this routine's payload type\nif (bpf_ntohs(*(__be16 *)((__u8 *)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + {})) != {})\n  return XDP_PASS;",
      FRAME_TAG_OFFSET, FRAME_TAG_OFFSET + 1, FRAME_TAG_OFFSET, tag);
}

/**
 * `sender_is_member(position, saddr, sport)`: whether a frame naming sender `position` came from the endpoint the
 * peer list gives that position, the same check the user-space receive makes. One case per discovered remote; self
 * has none, so this node's own frames never vote; a position the cluster does not have falls to the default.
 * `saddr` and `sport` are the frame's IPv4 source and UDP source port as they sit in the packet.
 * \param remotes the cluster's discovered remotes, each with its position, address and port
 */
inline gen::Function member_endpoint_function(std::span<const system::RemoteSystem> remotes) {
  std::string cases;
  for (const system::RemoteSystem &remote : remotes) {
    cases += fmt::format("    case {}: return saddr == {}U && sport == bpf_htons({});\n", remote.position().value,
                         remote.interface().default_ip().get_network_u32(), remote.port());
  }
  return {.qualifiers = "static inline __attribute__((always_inline))",
          .return_type = "int",
          .name = "sender_is_member",
          .parameters = "__u32 position, __u32 saddr, __u16 sport",
          .body = fmt::format(R"(
  switch (position) {{
{}    default: return 0;
  }}
    )",
                              cases)};
}

/** The C expression of a frame's sender position: the header's fifth and sixth bytes (`FRAME_SENDER_OFFSET`), network
 * order. */
inline constexpr std::string_view SENDER_POSITION =
    "bpf_ntohs(*(__be16 *)((__u8 *)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + 4))";
static_assert(FRAME_SENDER_OFFSET == 4, "SENDER_POSITION spells the sender's offset");

}  // namespace commpass::xdp::snippets
