// The dispatcher's chain over its used word. The embedded dispatcher is on the loopback, every slot replaced by a
// counting sub-program. The kernel's word is written directly and the chain run once by bpf_prog_test_run. Only
// the slots whose bit is set run, in order. A slot's bit follows its link (set by emplace, cleared by remove).
#include "xdp/attach_mode.h"
#include "xdp/gen/code_builder.h"
#include "xdp/operations.h"
#include "xdp/programs/dispatcher.h"
#include "xdp/programs/subprogram.h"
#include "xdp_access.h"

#include <array>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <gtest/gtest.h>
#include <linux/bpf.h>
#include <net/if.h>
#include <unistd.h>

using namespace commpass;

namespace {
constexpr std::size_t SLOTS = 16;

/** The first four bytes of the frames the test runs. The counting sub-programs count those frames alone, so the
 * loopback's own traffic does not reach the counters. That traffic is a few packets a second on a node with local
 * daemons, and the dispatcher on lo sees it too. Little-endian on the wire. */
constexpr std::uint32_t MARKER = 0xC0FFEE01U;

// A sub-program that bumps its slot's counter for a frame that carries MARKER, in a map the sixteen share, and
// lets the chain go on (returns 0). Its section is one libbpf does not know ("recv", the routines' section). A
// known one such as "xdp" would set an expected attach type, which the kernel refuses on an extension program
// (EINVAL before the verifier, no log).
class Counting : public xdp::SubProgram {
 public:
  Counting(int calls_fd, std::size_t slot) : SubProgram(generate(calls_fd, slot), "count") {}

 private:
  static xdp::gen::CodeBuilder generate(int calls_fd, std::size_t slot) {
    return xdp::gen::CodeBuilder()
        .add_map(xdp::gen::Map{.name = "calls",
                               .map_type = BPF_MAP_TYPE_ARRAY,
                               .key_type = {"__u32", sizeof(std::uint32_t)},
                               .value_type = {"__u64", sizeof(std::uint64_t)},
                               .max_entries = SLOTS,
                               .reuse_fd = calls_fd})
        .add_function(xdp::gen::Function{
            .section = "recv",
            .return_type = "int",
            .name = "count",
            .parameters = "struct xdp_md *ctx",
            .body = fmt::format(
                "void *data = (void *) (long) ctx->data;\nvoid *end = (void *) (long) ctx->data_end;\nif (data + 4 > end || *(__u32 *) data != {}u) return 0;\n__u32 key = {};\n__u64 *n = bpf_map_lookup_elem(&calls, &key);\nif (n) __sync_fetch_and_add(n, 1);\nreturn 0;\n",
                MARKER, slot)});
  }
};

int counters_map() {
  return xdp::operations::create_map(xdp::gen::Map{.name = "calls",
                                                   .map_type = BPF_MAP_TYPE_ARRAY,
                                                   .key_type = {"__u32", sizeof(std::uint32_t)},
                                                   .value_type = {"__u64", sizeof(std::uint64_t)},
                                                   .max_entries = SLOTS});
}

std::uint64_t calls(int map_fd, std::uint32_t slot) {
  std::uint64_t count = 0;
  EXPECT_EQ(bpf_map_lookup_elem(map_fd, &slot, &count), 0) << strerror(errno);
  return count;
}

// One 64-byte frame carrying MARKER through the dispatcher's program, by the kernel's test run. Returns the
// chain's verdict.
std::uint32_t run_once(const xdp::Dispatcher &dispatcher) {
  std::array<std::uint8_t, 64> frame{};
  std::memcpy(frame.data(), &MARKER, sizeof(MARKER));  // the host is little-endian: the bytes the program compares
  bpf_test_run_opts opts{};
  opts.sz = sizeof(opts);
  opts.data_in = frame.data();
  opts.data_size_in = frame.size();
  opts.repeat = 1;
  EXPECT_EQ(bpf_prog_test_run_opts(test_support::XdpAccess::program_fd(dispatcher), &opts), 0) << strerror(errno);
  return opts.retval;
}
}  // namespace

TEST(DispatcherChain, OnlyTheUsedSlotsRunAndAClearedBitStopsItsSlot) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "the dispatcher attaches to lo, which requires root";
  }

  const int loopback = static_cast<int>(if_nametoindex("lo"));
  const auto dispatcher = xdp::Dispatcher::shared(loopback, xdp::probe_support(loopback));
  const int map_fd = counters_map();
  ASSERT_GE(map_fd, 0);
  for (std::size_t slot = 0; slot < SLOTS; ++slot) {
    ASSERT_EQ(dispatcher->emplace_program<Counting>(map_fd, slot), slot);
  }
  EXPECT_EQ(dispatcher->used_word(), 0xFFFFU) << "every slot holds a program";

  // Bits 0 and 15 alone: those two slots run, the others do not.
  test_support::XdpAccess::set_used_word(*dispatcher, 0b1000'0000'0000'0001U);
  EXPECT_EQ(run_once(*dispatcher), XDP_PASS) << "a slot returning 0 lets the chain go on to the end";
  EXPECT_EQ(calls(map_fd, 0), 1U);
  EXPECT_EQ(calls(map_fd, 15), 1U);
  EXPECT_EQ(calls(map_fd, 7), 0U) << "a slot whose bit is clear is not called";
  EXPECT_EQ(calls(map_fd, 1), 0U);

  // Every bit: slot 7 runs for the first time, slots 0 and 15 for the second.
  test_support::XdpAccess::set_used_word(*dispatcher, 0xFFFFU);
  EXPECT_EQ(run_once(*dispatcher), XDP_PASS);
  EXPECT_EQ(calls(map_fd, 7), 1U);
  EXPECT_EQ(calls(map_fd, 0), 2U);
  EXPECT_EQ(calls(map_fd, 15), 2U);
  close(map_fd);
}

TEST(DispatcherChain, TheBitFollowsTheLink) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "the dispatcher attaches to lo, which requires root";
  }

  const int loopback = static_cast<int>(if_nametoindex("lo"));
  const auto dispatcher = xdp::Dispatcher::shared(loopback, xdp::probe_support(loopback));
  EXPECT_EQ(dispatcher->used_word(), 0U) << "a fresh dispatcher calls nothing";
  const int map_fd = counters_map();
  ASSERT_GE(map_fd, 0);

  ASSERT_EQ(dispatcher->emplace_program<Counting>(map_fd, 0), 0U);
  EXPECT_EQ(dispatcher->used_word(), 1U) << "set after the link";
  (void) run_once(*dispatcher);
  EXPECT_EQ(calls(map_fd, 0), 1U);

  dispatcher->remove(0);
  EXPECT_EQ(dispatcher->used_word(), 0U) << "cleared with the link";
  (void) run_once(*dispatcher);
  EXPECT_EQ(calls(map_fd, 0), 1U) << "a removed slot is not called";
  close(map_fd);
}
