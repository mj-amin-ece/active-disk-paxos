// The clean ABD program (examples/clean/c_abd.h) over the loopback: three UDP instances in one process. Two serve on
// their own threads; the third writes and reads the register on the message plane. The protocol's cases are tested
// with the cores (abd_test.cpp). Here the program on the current API does what the paper's program did.
#include "abd_core.h"
#include "abd_shared.h"
#include "c_abd.h"
#include "commpass.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
constexpr std::uint16_t BASE_PORT = 13751;

/** Three nodes, every one a replica of the register; r1 and r2 serve on threads, r0 is the caller's. */
struct Rig {
  std::vector<std::unique_ptr<Commpass>> instances;
  std::vector<std::unique_ptr<cabd::AtomicRegister<std::uint16_t>>> registers;
  std::vector<std::thread> servers;

  Rig() {
    Commpass::RemoteNodesList peers;
    for (std::uint16_t index = 0; index < 3; ++index) {
      peers.emplace_back("r" + std::to_string(index), "127.0.0.1:" + std::to_string(BASE_PORT + index));
    }
    std::vector<std::future<Commpass>> inits;
    inits.reserve(3);
    for (std::uint16_t index = 0; index < 3; ++index) {
      inits.push_back(std::async(std::launch::async, [&peers, index] {
        return Commpass::init("lo", peers,
                              Commpass::Options{.backend = backends::Kind::UDP,
                                                .port = static_cast<std::uint16_t>(BASE_PORT + index),
                                                .bootstrap_timeout = 10s});
      }));
    }
    for (auto &init : inits) {
      instances.push_back(std::make_unique<Commpass>(init.get()));
    }
    for (auto &instance : instances) {
      registers.push_back(
          std::make_unique<cabd::AtomicRegister<std::uint16_t>>(*instance, "bench", registers::Plane::MESSAGE));
    }
    for (std::size_t index = 1; index < 3; ++index) {
      servers.emplace_back([this, index] { instances[index]->run(); });
    }
  }

  ~Rig() {
    for (std::size_t index = 1; index < 3; ++index) {
      instances[index]->stop();
    }
    for (std::thread &server : servers) {
      server.join();
    }
  }
};
}  // namespace

TEST(CleanAbd, AWriteThenAReadReturnsTheValueOnTheMessagePlane) {
  Rig rig;
  cabd::AtomicRegister<std::uint16_t> &handle = *rig.registers[0];
  EXPECT_EQ(handle.plane(), registers::Plane::MESSAGE);
  ASSERT_TRUE(handle.write(42, 2000ms)) << "the write did not reach a quorum";
  const std::optional<std::uint16_t> value = handle.read(2000ms);
  ASSERT_TRUE(value.has_value()) << "the read did not reach a quorum";
  EXPECT_EQ(*value, 42);
}

TEST(CleanAbd, AReadAfterAQuietWriteIsFastAndTheNextWriteIsSeen) {
  Rig rig;
  cabd::AtomicRegister<std::uint16_t> &handle = *rig.registers[0];
  ASSERT_TRUE(handle.write(7, 2000ms));
  (void) handle.read(2000ms);  // the first read may still write back to the one replica the write's quorum missed
  const std::uint64_t fast_before = handle.fast_reads();
  ASSERT_EQ(handle.read(2000ms).value_or(0), 7);
  EXPECT_EQ(handle.fast_reads(), fast_before + 1) << "a quiet register's read is one round trip";
  ASSERT_TRUE(handle.write(8, 2000ms));
  EXPECT_EQ(handle.read(2000ms).value_or(0), 8);
}

// `Plane::AUTO` is for `with_auto` to resolve, so the constructor throws `std::runtime_error` on it. A constructor
// that took AUTO would dereference a register it had not created.
TEST(CleanAbd, TheConstructorRefusesTheAutoPlane) {
  Rig rig;
  EXPECT_THROW((cabd::AtomicRegister<std::uint16_t>(*rig.instances[0], "auto", registers::Plane::AUTO)),
               std::runtime_error);
}

// The clean program is one file by design, so it keeps its own copies of the pieces the three cores share
// (examples/protocols/abd_shared.h, and `majority` of abd_core.h). The copies must say the same thing. The test
// compares the two rules over a grid of tags, the word's packing at the edges of every field and the cluster gate's
// text. It then compares the majority of every cluster size and the two operations over a mask of ranks.
TEST(CleanAbd, ItsCopiesOfTheSharedRulesAgreeWithTheCores) {
  // The two rules, over a grid of tags: small ones around 42 and the two ends of the 64-bit order, the top written as
  // the complement of zero.
  static constexpr std::array<std::uint64_t, 6> BITS{0U, 1U, 41U, 42U, 43U, ~std::uint64_t{0}};
  for (const bool swapped : {false, true}) {
    for (const std::uint64_t observed : BITS) {
      for (const std::uint64_t target : BITS) {
        EXPECT_EQ(cabd::detail::cas_done(swapped, observed, target), abd_shared::cas_done(swapped, observed, target));
      }
    }
  }
  for (std::size_t agreeing = 0; agreeing < 5; ++agreeing) {
    for (std::size_t quorum = 1; quorum < 5; ++quorum) {
      EXPECT_EQ(cabd::detail::fast_read_ok(agreeing, quorum), abd_shared::fast_read_ok(agreeing, quorum));
    }
  }

  // The word's packing, at the edges of every field. The largest seq the field holds is SEQ_BITS ones.
  static constexpr std::uint64_t TOP_SEQ = (std::uint64_t{1} << cabd::CasWord::SEQ_BITS) - 1;
  for (const std::uint64_t seq : {std::uint64_t{0}, std::uint64_t{1}, TOP_SEQ}) {
    for (const std::uint8_t wid : {std::uint8_t{0}, std::uint8_t{31}, std::uint8_t{32}}) {
      for (const std::uint16_t value : {std::uint16_t{0}, std::uint16_t{0xFFFF}}) {
        EXPECT_EQ(cabd::CasWord::make(seq, wid, value).raw, abd_shared::CasWord::make(seq, wid, value).raw);
      }
    }
  }
  EXPECT_EQ(cabd::CasWord::MAX_MEMBERS, abd_shared::CasWord::MAX_MEMBERS);
  EXPECT_EQ(cabd::CasWord::MAX_VALUE_BYTES, abd_shared::CasWord::MAX_VALUE_BYTES);
  EXPECT_EQ(std::string(cabd::ONE_SIDED_CLUSTER_CAP_TEXT), std::string(abd_shared::ONE_SIDED_CLUSTER_CAP_TEXT));

  // The majority, for every cluster size a mask of ranks can hold.
  for (std::size_t replicas = 1; replicas <= 64; ++replicas) {
    EXPECT_EQ(cabd::detail::majority(replicas), abd::majority(replicas)) << "replicas=" << replicas;
  }

  // The two operations over the program's `have` and `done` masks, on every rank of a mask. The cores test a rank
  // with `in_set` and add one by an "or" with `bit_of`.
  static constexpr std::array<std::uint64_t, 4> MASKS{0U, 1U, 0xAAAA'AAAA'AAAA'AAAAULL, ~std::uint64_t{0}};
  for (const std::uint64_t mask : MASKS) {
    for (std::size_t rank = 0; rank < 64; ++rank) {
      EXPECT_EQ(cabd::detail::in_set(mask, rank), abd_shared::in_set(mask, rank))
          << "mask=" << mask << " rank=" << rank;
      std::uint64_t grown = mask;
      cabd::detail::add_to_set(grown, rank);
      // The set with the rank's bit added, as the shared helper builds it.
      EXPECT_EQ(grown, mask | abd_shared::bit_of(rank)) << "mask=" << mask << " rank=" << rank;
    }
  }
}
