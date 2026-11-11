#include "xdp/programs/subprogs/quorum.h"

#include "utils/error.h"
#include "xdp/gen/snippets.h"

#include <bpf/libbpf.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * The quorum program's C (layer 6, xdp): the frame filter, the tag, the sender gate, the condition, the round key,
 * the vote, the once-per-round firing, the updates. Also the map's mmap the handle reads.
 */

namespace commpass::xdp {

namespace {
/** `bytes` rounded up to whole pages: what a BPF map's mmap takes. */
std::size_t whole_pages(std::size_t bytes) {
  const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  return ((bytes + page - 1) / page) * page;
}

/** The round's layout the handle reads, as `snippets::quorum_round_declaration` lays it out: the key (eight bytes),
 * then the open flag, the done flag and the tally (one byte each). */
constexpr std::size_t ROUND_KEY_OFFSET = 0;
constexpr std::size_t ROUND_OPEN_OFFSET = sizeof(std::uint64_t);
constexpr std::size_t ROUND_TALLY_OFFSET = sizeof(std::uint64_t) + 2;
}  // namespace

std::size_t Quorum::checked_shape(std::size_t min_quorum, std::size_t rounds) {
  if (min_quorum == 0) {
    throw LogicError(ErrorCode::BAD_ARGUMENT, "a kernel-side quorum's threshold is at least one sender");
  }
  if (rounds == 0) {
    throw LogicError(ErrorCode::BAD_ARGUMENT, "a kernel-side quorum keeps at least one round");
  }
  return min_quorum;
}

meta::Expression Quorum::checked_key(const meta::Expression &key, std::uint16_t tag, std::size_t packet_size,
                                     std::size_t state_size) {
  key.validate(tag, packet_size, state_size);
  return key;
}

gen::CodeBuilder Quorum::generate_code(int state_fd, system::Cluster &cluster, std::uint16_t tag,
                                       std::size_t min_quorum, std::size_t packet_size, std::size_t state_size,
                                       const meta::Condition &condition, const meta::Updates &updates,
                                       const meta::Expression &key, std::size_t rounds) {
  // The voters are positions: the bitmap is sized by the cluster, and a sender's bit is the position its frame
  // header names. Two processes on one host are thus two voters. The rounds and `min_quorum` are the registration's.
  return gen::CodeBuilder()
      .filter_port(cluster.local().port())
      .setup_state(state_size, state_fd)
      .setup_quorum(cluster.size(), rounds, min_quorum)
      .add_function(snippets::member_endpoint_function(cluster.remotes()))
      // The prologue is spelled here as in the receive and timeout sub-programs: each pastes its own text and the
      // golden test pins all three.
      .add_function(gen::Function{
          .section = "recv",
          .return_type = "int",
          .name = "receive",
          .parameters = "struct xdp_md *ctx",
          .body =
              fmt::format(R"(
void *data_start = (void *)(long)ctx->data;
void *data_end = (void *)(long)ctx->data_end;
if (!is_commpass_frame(data_start, data_end))
  return XDP_PASS;
{tag_check}

// The sender position the header names, from the endpoint the peer list
// gives it: another cluster's frame, a forged sender or this node's own frame
// casts no vote (and passes on).
struct iphdr *ip = (struct iphdr *)(data_start + sizeof (struct ethhdr));
struct udphdr *udp = (struct udphdr *)(data_start + sizeof (struct ethhdr) + sizeof (struct iphdr));
__u32 position = {sender_position};
if (!sender_is_member(position, ip->saddr, udp->source))
  return XDP_PASS;

__u32 packet_size = {packet_size};
__u8 *packet = (__u8*)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + COMMPASS_FRAME_HDR;
if ((void*)(packet + packet_size) > data_end)
  return XDP_PASS;

int key = 0;
__u8 *state = bpf_map_lookup_elem(&state_map, &key);
if (!state)
  return XDP_PASS;

if (!({condition})) {{
  return XDP_PASS;
}}

// The frame's round: the key read from the payload (0 for the one-round
// form). The key modulo the table's size decides the entry it takes.
__u64 round_key = (__u64)({round_key});
// The tally after this frame's vote, or 0 when it counted nothing: a
// stranger's position, a repeat voter, a late key, a round that fired.
__u8 q = quorum_add(position, round_key);
if (q != {threshold})
  return RETURN_NOW | XDP_DROP;

{updates}
return XDP_PASS; // the firing frame passes on, so a user-space routine of the type may see it too.
          )",
                          fmt::arg("tag_check", snippets::tag_check(tag)),
                          fmt::arg("sender_position", snippets::SENDER_POSITION), fmt::arg("packet_size", packet_size),
                          fmt::arg("condition", condition.to_string()), fmt::arg("round_key", key.to_string()),
                          fmt::arg("threshold", min_quorum), fmt::arg("updates", updates.to_string()))});
}

Quorum::Quorum(int state_fd, system::Cluster &cluster, std::uint16_t tag, std::size_t min_quorum,
               std::size_t packet_size, std::size_t state_size, const meta::Condition &condition,
               const meta::Updates &updates, const meta::Expression &key, std::size_t rounds)
    : SubProgram(generate_code(state_fd, cluster, tag, checked_shape(min_quorum, rounds), packet_size, state_size,
                               checked(condition, updates, tag, packet_size, state_size), updates,
                               checked_key(key, tag, packet_size, state_size), rounds),
                 "receive"),
      m_rounds(rounds), m_stride(snippets::quorum_round_bytes(cluster.size())) {}

Quorum::~Quorum() {
  if (m_mapping != nullptr) {
    ::munmap(m_mapping, m_mapping_bytes);
  }
}

void Quorum::ensure_mapped() {
  if (m_mapping != nullptr) {
    return;
  }

  const struct bpf_map *map = bpf_object__find_map_by_name(m_object.get(), "quorum_map");
  if (map == nullptr) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "the quorum program has no quorum_map");
  }
  const int map_fd = bpf_map__fd(map);
  if (map_fd < 0) {
    throw EnvironmentError(
        ErrorCode::XDP_SETUP,
        "the quorum map is not loaded yet: the handle is usable once the registration attached the program");
  }

  m_mapping_bytes = whole_pages(m_rounds * m_stride);
  void *address = ::mmap(nullptr, m_mapping_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, map_fd, 0);
  if (address == MAP_FAILED) {
    throw EnvironmentError(ErrorCode::XDP_SETUP,
                           fmt::format("the quorum map could not be mapped: {}", std::strerror(errno)));
  }
  m_mapping = address;
}

void Quorum::reset_rounds() {
  ensure_mapped();
  std::memset(m_mapping, 0, m_rounds * m_stride);
}

std::uint8_t Quorum::tally(std::uint64_t key) {
  ensure_mapped();
  const auto *round = static_cast<const std::uint8_t *>(m_mapping) + ((key % m_rounds) * m_stride);
  std::uint64_t held = 0;
  std::memcpy(&held, round + ROUND_KEY_OFFSET, sizeof(held));
  if (round[ROUND_OPEN_OFFSET] == 0 || held != key) {
    return 0;
  }
  return round[ROUND_TALLY_OFFSET];
}

}  // namespace commpass::xdp
