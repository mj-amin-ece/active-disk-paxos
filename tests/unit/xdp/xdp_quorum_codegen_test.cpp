#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/update.h"
#include "peers.h"
#include "system/cluster.h"
#include "utils/error.h"
#include "xdp/gen/code_builder.h"
#include "xdp/gen/snippets.h"
#include "xdp/programs/subprogs/quorum.h"
#include "xdp/programs/subprogs/receive.h"
#include "xdp/programs/subprogs/timeout.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <utility>

using namespace commpass;

namespace {

// The byte of `struct quorum_round` that holds the vote bit of cluster
// position `index`, mirroring the generated C's arithmetic. The round's header
// comes first (the key, the two flags, the tally), then the bitmap.
constexpr std::size_t byte_of(std::size_t index) {
  return xdp::snippets::QUORUM_ROUND_HEADER + (index / 8);
}

struct Probe {
  int value;
};

}  // namespace

// quorum_map's value is a round: its header plus one bit per possible voter. The first argument is the position
// count; passing the quorum threshold instead is the defect this suite pins down.
TEST(XdpQuorumCodegen, MapValueHoldsOneBitPerPosition) {
  // {positions, expected bitmap bytes}: ceil(positions / 8), never fewer than one.
  const std::array<std::pair<std::size_t, std::size_t>, 6> cases{{{0, 1}, {1, 1}, {8, 1}, {9, 2}, {16, 2}, {17, 3}}};

  for (const auto &[positions, expected] : cases) {
    const auto map = xdp::snippets::quorum_map(positions, 4);
    EXPECT_EQ(xdp::snippets::quorum_bitmap_bytes(positions), expected) << "positions=" << positions;
    // The declared C type and the byte count the loader would use come from
    // one computation, so the kernel-side and the user-space views of this
    // map cannot drift apart.
    EXPECT_EQ(map.value_type.size, xdp::snippets::quorum_round_bytes(positions)) << "positions=" << positions;
    EXPECT_EQ(map.value_type.text, "struct quorum_round") << "positions=" << positions;
    EXPECT_EQ(map.max_entries, 4U) << "the rounds size the map, not the threshold";

    // The property that matters: no position a sender can have addresses a
    // byte past the value.
    for (std::size_t position = 0; position < positions; ++position) {
      EXPECT_LT(byte_of(position), map.value_type.size) << "positions=" << positions << " position=" << position;
    }
  }
}

// The map is sized by the positions, not by the quorum threshold: the bit of a
// sender is its position. Take 10 positions behind a threshold of 2, more
// than 8 * ceil(threshold / 8). Sized by the threshold, the map value would
// hold one bitmap byte, and the last position's bit would land past it. The
// eBPF verifier would refuse the program at load time, so the pure quorum
// would never attach.
TEST(XdpQuorumCodegen, BitmapIsSizedByPositionsNotByTheThreshold) {
  static constexpr std::size_t POSITIONS = 10;
  static constexpr std::size_t MIN_HOSTS = 2;

  // Precondition: the two quantities really disagree, so this test cannot pass
  // by coincidence.
  ASSERT_NE(xdp::snippets::quorum_bitmap_bytes(POSITIONS), xdp::snippets::quorum_bitmap_bytes(MIN_HOSTS));
  ASSERT_EQ(xdp::snippets::quorum_bitmap_bytes(MIN_HOSTS), 1U)
      << "sized by the threshold, the bitmap is one byte: room for 8 positions";

  xdp::gen::CodeBuilder builder;
  builder.setup_quorum(POSITIONS, 1, MIN_HOSTS);

  ASSERT_EQ(builder.maps().size(), 1U);
  const auto &map = builder.maps().front();
  EXPECT_EQ(map.name, "quorum_map");
  EXPECT_EQ(map.value_type.size, xdp::snippets::quorum_round_bytes(POSITIONS));
  EXPECT_EQ(map.value_type.text, "struct quorum_round");

  const std::string source = builder.build();
  EXPECT_NE(source.find("__u8 bits[2];"), std::string::npos) << "the bitmap covers ten positions: " << source;
  EXPECT_NE(source.find("__type(value, struct quorum_round);"), std::string::npos) << source;
  // The bound the generated program applies is the position count.
  EXPECT_NE(source.find("if (position >= " + std::to_string(POSITIONS) + ")"), std::string::npos) << source;
  for (std::size_t position = 0; position < POSITIONS; ++position) {
    EXPECT_LT(byte_of(position), map.value_type.size) << "position " << position << " addresses past the map value";
  }
}

// A sender position the cluster does not have must not be able to vote: the
// bound check precedes the bitmap write and fails closed. The position comes
// from the frame header, so the program has no IP switch and two processes on
// one host are two voters.
TEST(XdpQuorumCodegen, APositionOutsideTheClusterCannotSetAnyVoteBit) {
  static constexpr std::size_t POSITIONS = 4;

  xdp::gen::CodeBuilder builder;
  builder.setup_quorum(POSITIONS, 1, 1);
  const std::string source = builder.build();

  EXPECT_NE(source.find("__u8 quorum_add(__u32 position, __u64 key)"), std::string::npos) << source;
  EXPECT_EQ(source.find("ip_mapper"), std::string::npos) << "no IP switch: the sender is the frame header's position";
  const std::size_t guard = source.find("if (position >= " + std::to_string(POSITIONS) + ")");
  const std::size_t first_write = source.find("r->bits[block] |=");
  ASSERT_NE(guard, std::string::npos) << source;
  ASSERT_NE(first_write, std::string::npos);
  EXPECT_LT(guard, first_write) << "the bounds check must precede the bitmap write";

  // Failing closed matters: quorum_add returns __u8, so a `return -1` would
  // reach the caller as 255 and satisfy any threshold.
  EXPECT_EQ(source.find("return -1;"), std::string::npos) << "quorum_add returns -1 as a __u8";

  // The arithmetic is unsigned, so `/ 8` lowers to a plain right shift rather
  // than the signed lsh32 + arsh32 sequence. The verifier then need not track
  // the bound through an arithmetic shift right to see that `block` is inside
  // the value.
  EXPECT_NE(source.find("__u32 block = position / 8;"), std::string::npos) << source;
  EXPECT_NE(source.find("__u32 bit = position % 8;"), std::string::npos) << source;
}

// A cluster of one (self, no remotes) still produces a well-formed map, and a
// bound in which nobody but self could vote.
TEST(XdpQuorumCodegen, AClusterOfOneHasOnePosition) {
  xdp::gen::CodeBuilder builder;
  builder.setup_quorum(1, 1, 1);
  const std::string source = builder.build();

  ASSERT_EQ(builder.maps().size(), 1U);
  EXPECT_EQ(builder.maps().front().value_type.size, xdp::snippets::quorum_round_bytes(1))
      << "the value must stay well-formed with one position";
  EXPECT_NE(source.find("__u8 bits[1];"), std::string::npos) << source;
  EXPECT_NE(source.find("if (position >= 1)"), std::string::npos) << source;
}

// Every kernel-side program filters by the frame header's magic and by the
// tag of its payload type, and reads the payload after the eight-byte header.
// The quorum counts the sender position the header carries; the echo (RETX)
// names this node as the sender. The generators take the state map's
// descriptor only (-1 here: no state, nothing is loaded), so no root.
TEST(XdpQuorumCodegen, TheProgramsReadThePayloadAfterTheFrameHeader) {
  const std::string receive =
      xdp::Receive::generate_code(-1, {}, 0x1234, sizeof(Probe), 8, meta::Condition("{} == 1", &Probe::value),
                                  meta::Updates{meta::Update("{} = 2", &Probe::value)}, meta::ReceiveAction::RETX, 2,
                                  13254)
          .build();
  EXPECT_NE(receive.find("#define COMMPASS_FRAME_HDR 8"), std::string::npos) << receive;
  EXPECT_NE(receive.find("sizeof (struct udphdr) + COMMPASS_FRAME_HDR;"), std::string::npos)
      << "the payload pointer: " << receive;
  EXPECT_NE(receive.find("is_commpass_frame(data_start, data_end)"), std::string::npos) << receive;
  EXPECT_NE(receive.find("hdr[0] != 197 || hdr[1] != 1"), std::string::npos) << receive;
  EXPECT_NE(receive.find("+ 2)) != 4660)"), std::string::npos) << "the tag check (0x1234 = 4660): " << receive;
  EXPECT_NE(receive.find("*(__be16 *)(fh + 4) = bpf_htons(2);"), std::string::npos)
      << "the echo's sender is this node (position 2): " << receive;
  EXPECT_EQ(receive.find("is_eth_ip_udp"), std::string::npos);

  const std::string timeout =
      xdp::Timeout::generate_code(-1, {}, 0x1234, 1000, sizeof(Probe), 8, meta::Condition("{} == 1", &Probe::value),
                                  meta::Updates{meta::Update("{} = 2", &Probe::value)},
                                  meta::Updates{meta::Update("{} = 3", &Probe::value)}, meta::ReceiveAction::DROP, 2,
                                  13254, false)
          .build();
  EXPECT_NE(timeout.find("sizeof (struct udphdr) + COMMPASS_FRAME_HDR;"), std::string::npos) << timeout;
  EXPECT_NE(timeout.find("is_commpass_frame(data_start, data_end)"), std::string::npos) << timeout;
  EXPECT_NE(timeout.find("+ 2)) != 4660)"), std::string::npos) << "the tag check: " << timeout;
}

// The quorum program counts the position the frame header names (the fifth
// and sixth bytes), not the source IP, and checks the tag like the others.
// The generator reads the cluster's size, which a hand-built Cluster has
// without root until it adds a remote.
TEST(XdpQuorumCodegen, TheQuorumCountsTheSenderPositionFromTheHeader) {
  system::Cluster cluster(std::string("lo"));
  const std::string quorum =
      xdp::Quorum::generate_code(-1, cluster, 0x0101, 2, sizeof(Probe), 8, meta::Condition("{} == 1", &Probe::value),
                                 meta::Updates{meta::Update("{} = 2", &Probe::value)}, meta::Expression("0"), 1)
          .build();

  EXPECT_NE(
      quorum.find(
          "__u32 position = bpf_ntohs(*(__be16 *)((__u8 *)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + 4));"),
      std::string::npos)
      << quorum;
  EXPECT_NE(quorum.find("quorum_add(position, round_key)"), std::string::npos) << quorum;
  EXPECT_EQ(quorum.find("ip_mapper"), std::string::npos)
      << "the position is the header's; the IP only checks it against the list: " << quorum;
  EXPECT_NE(quorum.find("+ 2)) != 257)"), std::string::npos) << "the tag check (0x0101 = 257): " << quorum;
  EXPECT_NE(quorum.find("if (q != 2)"), std::string::npos) << quorum;
}

// The XDP hook sees every frame on the interface, so a process's kernel-side
// routines act only on frames addressed to its own port. The filter matches
// the configured port rather than none, so co-hosted processes stay isolated.
// The echo swaps the UDP ports with the addresses, so an echo between two
// ports reaches the sender's.
TEST(XdpQuorumCodegen, TheFilterMatchesThisProcesssPortAndTheEchoSwapsThePorts) {
  const std::string receive =
      xdp::Receive::generate_code(-1, {}, 0x1234, sizeof(Probe), 8, meta::Condition("{} == 1", &Probe::value),
                                  meta::Updates{meta::Update("{} = 2", &Probe::value)}, meta::ReceiveAction::RETX, 2,
                                  14000)
          .build();
  EXPECT_NE(receive.find("#define COMMPASS_PORT 14000"), std::string::npos) << receive;
  EXPECT_NE(receive.find("udp->dest != bpf_htons(COMMPASS_PORT)"), std::string::npos) << "the filter: " << receive;
  EXPECT_NE(receive.find("udp->source = udp->dest;"), std::string::npos) << "the echo's port swap: " << receive;

  const std::string timeout =
      xdp::Timeout::generate_code(-1, {}, 0x1234, 1000, sizeof(Probe), 8, meta::Condition("{} == 1", &Probe::value),
                                  meta::Updates{meta::Update("{} = 2", &Probe::value)},
                                  meta::Updates{meta::Update("{} = 3", &Probe::value)}, meta::ReceiveAction::DROP, 2,
                                  14001, false)
          .build();
  EXPECT_NE(timeout.find("#define COMMPASS_PORT 14001"), std::string::npos) << timeout;
}

// A vote counts only when the frame comes from the endpoint the peer list
// gives its sender position. The user-space receive makes the same check, and
// it is the program's membership filter. Another cluster's frame, a forged
// sender or this node's own frame sets no bit.
TEST(XdpQuorumCodegen, AVoteCountsOnlyFromItsSendersEndpoint) {
  system::Cluster cluster(std::string("lo"));
  test_support::assign_positions(
      cluster, {{.name = "a", .ip = "10.0.0.1", .port = 13300}, {.name = "b", .ip = "10.0.0.2", .port = 13301}});
  cluster.add_remote(test_support::make_remote({.name = "a", .ip = "10.0.0.1", .port = 13300}));
  cluster.add_remote(test_support::make_remote({.name = "b", .ip = "10.0.0.2", .port = 13301}));

  const std::string quorum =
      xdp::Quorum::generate_code(-1, cluster, 0x0101, 2, sizeof(Probe), 8, meta::Condition("{} == 1", &Probe::value),
                                 meta::Updates{meta::Update("{} = 2", &Probe::value)}, meta::Expression("0"), 1)
          .build();

  EXPECT_NE(quorum.find(fmt::format("#define COMMPASS_PORT {}", cluster.local().port())), std::string::npos) << quorum;
  EXPECT_NE(quorum.find("sender_is_member(position, ip->saddr, udp->source)"), std::string::npos) << quorum;
  EXPECT_NE(quorum.find(fmt::format("case 0: return saddr == {}U && sport == bpf_htons(13300);",
                                    net::IpAddress("10.0.0.1").get_network_u32())),
            std::string::npos)
      << quorum;
  EXPECT_NE(quorum.find(fmt::format("case 1: return saddr == {}U && sport == bpf_htons(13301);",
                                    net::IpAddress("10.0.0.2").get_network_u32())),
            std::string::npos)
      << quorum;
  EXPECT_EQ(quorum.find("case 2:"), std::string::npos) << "self has no case: its own frames do not vote";

  const auto check = quorum.find("sender_is_member(position, ip->saddr, udp->source)");
  const auto add = quorum.find("quorum_add(position, round_key)");
  ASSERT_NE(add, std::string::npos) << quorum;
  EXPECT_LT(check, add) << "the membership check precedes the vote";
}

// Every generated helper the verifier must inline says so. "static inline"
// alone leaves the choice to the compiler, and a helper left as a call fails
// the load.
TEST(Snippets, EveryInlinedHelperCarriesTheAttribute) {
  for (const xdp::gen::Function &function :
       {xdp::snippets::is_commpass_frame(), xdp::snippets::addr_swap_function(1),
        xdp::snippets::quorum_add_function(3, 1, 1), xdp::snippets::member_endpoint_function({})}) {
    ASSERT_TRUE(function.qualifiers.has_value()) << function.name;
    EXPECT_NE(function.qualifiers->find("__attribute__((always_inline))"), std::string::npos)
        << function.name << ": " << *function.qualifiers;
  }
}

// The receive program (and so the kernel-side ack) and the timeout program
// gate on the sender as the quorum program does. The frame header's position
// must name a member whose endpoint is the frame's source. A frame from a
// stranger with the right tag passes to the stack.
TEST(ReceiveProgram, GatesOnTheSenderLikeTheQuorumProgram) {
  system::Cluster cluster(std::string("lo"));
  test_support::assign_positions(cluster, {{.name = "a", .ip = "10.0.0.1", .port = 13300}});
  cluster.add_remote(test_support::make_remote({.name = "a", .ip = "10.0.0.1", .port = 13300}));

  const std::string receive = xdp::Receive::generate_code(-1, cluster.remotes(), 0x1234, sizeof(Probe), 8,
                                                          meta::Condition("{} == 1", &Probe::value),
                                                          meta::Updates{meta::Update("{} = 2", &Probe::value)},
                                                          meta::ReceiveAction::RETX, 2, 14000)
                                  .build();
  EXPECT_NE(receive.find("if (!sender_is_member(position, ip->saddr, udp->source))\n  return XDP_PASS;"),
            std::string::npos)
      << receive;
  EXPECT_NE(receive.find(fmt::format("case 0: return saddr == {}U && sport == bpf_htons(13300);",
                                     net::IpAddress("10.0.0.1").get_network_u32())),
            std::string::npos)
      << receive;

  const std::string timeout = xdp::Timeout::generate_code(-1, cluster.remotes(), 0x1234, 1000, sizeof(Probe), 8,
                                                          meta::Condition("{} == 1", &Probe::value),
                                                          meta::Updates{meta::Update("{} = 2", &Probe::value)},
                                                          meta::Updates{meta::Update("{} = 3", &Probe::value)},
                                                          meta::ReceiveAction::DROP, 2, 14001, false)
                                  .build();
  EXPECT_NE(timeout.find("if (!sender_is_member(position, ip->saddr, udp->source))\n  return XDP_PASS;"),
            std::string::npos)
      << timeout;

  // The gate sits after the frame and tag checks and before the condition.
  const auto gate = receive.find("sender_is_member(position");
  const auto condition = receive.find("if (!((*(__s32 *)");
  ASSERT_NE(gate, std::string::npos);
  ASSERT_NE(condition, std::string::npos);
  EXPECT_LT(gate, condition);
}

// A routine that reads no state must not declare a zero-byte state map: the
// kernel refuses one (EINVAL), so no such routine could ever load. It gets a
// one-byte map nobody reads.
TEST(CodeBuilder, ARoutineWithoutAStateGetsAOneByteMap) {
  const std::string none = xdp::gen::CodeBuilder().setup_state(0, -1).build();
  EXPECT_NE(none.find("__u8[1]"), std::string::npos) << none;
  EXPECT_EQ(none.find("__u8[0]"), std::string::npos) << none;
  const std::string some = xdp::gen::CodeBuilder().setup_state(24, -1).build();
  EXPECT_NE(some.find("__u8[24]"), std::string::npos) << some;
}

namespace {
struct Other {
  int field;
};
}  // namespace

// A routine's condition and updates are validated against its payload and state before any code is generated,
// through the static the three constructors share.
TEST(XdpCodegen, AConditionOfAnotherTypeIsRefusedBeforeGeneration) {
  const meta::Updates updates{meta::Update("{} = 2", &Probe::value)};
  const meta::Condition of_another_type("{} == 1", &Other::field);
  try {
    (void) xdp::Receive::checked(of_another_type, updates, meta::tag_of<Probe>(), sizeof(Probe), 8);
    FAIL() << "a condition over another type";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::DSL_FIELD);
  }

  const meta::Condition of_the_payload("{} == 1", &Probe::value);
  EXPECT_NO_THROW((void) xdp::Receive::checked(of_the_payload, updates, meta::tag_of<Probe>(), sizeof(Probe), 8));
}

// The paper's quorum in the kernel: the program drops every matching frame but
// the one that brings a round's tally to the threshold. That frame runs the
// updates and passes; a repeat voter and a late sender run nothing. Updates on
// every matching frame from the threshold on would be the wrong rule.
TEST(XdpQuorumCodegen, TheProgramRunsItsUpdatesOnceWhenTheTallyReachesTheThreshold) {
  system::Cluster cluster(std::string("lo"));
  const std::string quorum =
      xdp::Quorum::generate_code(-1, cluster, 0x0101, 2, sizeof(Probe), 8, meta::Condition("{} == 1", &Probe::value),
                                 meta::Updates{meta::Update("{} = 2", &Probe::value)}, meta::Expression("0"), 1)
          .build();

  const std::size_t gate = quorum.find("if (q != 2)");
  ASSERT_NE(gate, std::string::npos) << quorum;
  const std::size_t drop = quorum.find("return RETURN_NOW | XDP_DROP;", gate);
  ASSERT_NE(drop, std::string::npos) << "every frame but the firing one is dropped: " << quorum;
  EXPECT_EQ(quorum.find("q < 2"), std::string::npos) << quorum;
  EXPECT_EQ(quorum.find("q > 2"), std::string::npos) << quorum;
  EXPECT_NE(quorum.find("= 2", drop), std::string::npos) << "the update follows the gate: " << quorum;
}

// The keyed form: one entry per round key in a table of `rounds` entries, the
// key an expression over the payload, read after the condition.
TEST(XdpQuorumCodegen, AKeyedProgramKeepsOneEntryPerKey) {
  system::Cluster cluster(std::string("lo"));
  const meta::Expression key("{}", &Probe::value);
  const std::string quorum =
      xdp::Quorum::generate_code(-1, cluster, 0x0101, 2, sizeof(Probe), 8, meta::Condition("{} == 1", &Probe::value),
                                 meta::Updates{meta::Update("{} = 2", &Probe::value)}, key, 8)
          .build();

  EXPECT_NE(quorum.find("#define QUORUM_ROUNDS 8"), std::string::npos) << quorum;
  EXPECT_NE(quorum.find("key % QUORUM_ROUNDS"), std::string::npos) << quorum;
  EXPECT_NE(quorum.find("__u64 round_key = (__u64)(" + key.to_string() + ");"), std::string::npos) << quorum;
  EXPECT_NE(quorum.find("quorum_add(position, round_key)"), std::string::npos) << quorum;
  EXPECT_NE(quorum.find("__uint(max_entries, 8);"), std::string::npos) << "the map holds the rounds: " << quorum;
}

// The claim rule in C: a greater key claims the entry (its tally reset), a
// smaller key is dropped, a done round runs nothing. The round is done at the
// threshold.
TEST(XdpQuorumCodegen, AGreaterKeyClaimsTheEntryASmallerOneIsDropped) {
  const std::string add = xdp::snippets::quorum_add_function(4, 8, 2).to_string();
  const std::size_t claim = add.find("r->key < key");
  ASSERT_NE(claim, std::string::npos) << add;
  EXPECT_NE(add.find("r->tally = 0;", claim), std::string::npos) << "the claim resets the tally: " << add;

  const std::size_t late = add.find("r->key > key");
  ASSERT_NE(late, std::string::npos) << add;
  EXPECT_NE(add.find("return 0;", late), std::string::npos) << "a late vote runs nothing: " << add;

  EXPECT_NE(add.find("if (r->done)"), std::string::npos) << add;
  EXPECT_NE(add.find("if (r->tally == 2)"), std::string::npos) << "the round is done at the threshold: " << add;
}

// A mmapable array stores its values at round_up(value_size, 8): the round
// struct's size is that stride by construction, so the handle reads every
// round where the kernel wrote it.
TEST(XdpQuorumCodegen, TheRoundStrideIsAMultipleOfEight) {
  for (const std::size_t positions : {0U, 1U, 8U, 9U, 16U, 17U, 64U}) {
    const std::size_t bytes = xdp::snippets::quorum_round_bytes(positions);
    EXPECT_EQ(bytes % 8, 0U) << positions;
    EXPECT_GE(bytes, xdp::snippets::QUORUM_ROUND_HEADER + xdp::snippets::quorum_bitmap_bytes(positions)) << positions;
    EXPECT_EQ(xdp::snippets::quorum_map(positions, 4).value_type.size, bytes) << positions;
  }
}

// The constructor throws `LogicError` (`bad-argument`) for the degenerate shapes before it compiles anything, so the
// test needs no root and no clang.
TEST(XdpQuorumCodegen, ZeroRoundsOrAZeroThresholdIsRefusedByCode) {
  system::Cluster cluster(std::string("lo"));
  const meta::Condition condition("{} == 1", &Probe::value);
  const meta::Updates updates{meta::Update("{} = 2", &Probe::value)};

  // The payload's own tag: the DSL check would otherwise refuse the condition first, as another type's.
  const auto code_of = [&](std::size_t min_quorum, std::size_t rounds) -> std::optional<ErrorCode> {
    try {
      const xdp::Quorum quorum(-1, cluster, meta::tag_of<Probe>(), min_quorum, sizeof(Probe), 8, condition, updates,
                               meta::Expression("0"), rounds);
    } catch (const LogicError &error) {
      return error.code();
    }
    return std::nullopt;
  };

  EXPECT_EQ(code_of(2, 0), ErrorCode::BAD_ARGUMENT) << "zero rounds";
  EXPECT_EQ(code_of(0, 1), ErrorCode::BAD_ARGUMENT) << "a zero threshold";
}

// The timeout program's RETX swaps the addresses, the ports and the sender, as
// the receive program does; it does not return the frame as it was.
TEST(XdpTimeoutCodegen, TheEchoSwapsLikeTheReceiveProgram) {
  const auto generate = [](meta::ReceiveAction action) {
    return xdp::Timeout::generate_code(-1, {}, 0x1234, 1000, sizeof(Probe), 8,
                                       meta::Condition("{} == 1", &Probe::value),
                                       meta::Updates{meta::Update("{} = 2", &Probe::value)},
                                       meta::Updates{meta::Update("{} = 3", &Probe::value)}, action, 2, 14001, false)
        .build();
  };

  const std::string echo = generate(meta::ReceiveAction::RETX);
  const std::size_t swap = echo.find("swap_eth_ip_addr(data_start);");
  ASSERT_NE(swap, std::string::npos) << echo;
  EXPECT_LT(swap, echo.find("return RETURN_NOW | XDP_TX")) << "the swap precedes the echo's return: " << echo;
  EXPECT_NE(echo.find("*(__be16 *)(fh + 4) = bpf_htons(2);"), std::string::npos)
      << "the echo's sender is this node (position 2): " << echo;

  const std::string drop = generate(meta::ReceiveAction::DROP);
  EXPECT_EQ(drop.find("swap_eth_ip_addr(data_start);"), std::string::npos) << "no swap without an echo: " << drop;
}

// The timer is armed at registration by a syscall program the kernel runs
// once. A kernel without syscall programs (before 5.14) gets no such program,
// and the first matching packet arms the timer.
TEST(XdpTimeoutCodegen, TheArmProgramIsGeneratedOnlyWhenSyscallProgramsExist) {
  const auto generate = [](bool arm) {
    return xdp::Timeout::generate_code(-1, {}, 0x1234, 1000, sizeof(Probe), 8,
                                       meta::Condition("{} == 1", &Probe::value),
                                       meta::Updates{meta::Update("{} = 2", &Probe::value)}, meta::Updates({}),
                                       meta::ReceiveAction::DROP, 2, 14001, arm)
        .build();
  };

  const std::string armed = generate(true);
  const std::size_t arm = armed.find("SEC(\"syscall\")");
  ASSERT_NE(arm, std::string::npos) << armed;
  EXPECT_NE(armed.find("int arm(void *ctx)", arm), std::string::npos) << armed;
  EXPECT_NE(armed.find("bpf_timer_start(&tv->timer, TIMEOUT_NS, 0);", arm), std::string::npos)
      << "the arm program starts the timer: " << armed;

  const std::string unarmed = generate(false);
  EXPECT_EQ(unarmed.find("SEC(\"syscall\")"), std::string::npos) << unarmed;
  EXPECT_EQ(unarmed.find("int arm("), std::string::npos) << unarmed;
}
