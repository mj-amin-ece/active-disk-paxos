// FiDe-C, one-sided-write variant: FiDe's all-to-all failure detector on commpass with heartbeats that are one-sided
// WRITEs of a counter into every peer's memory. The monitor polls its local copies of the n-1 counters on a check grid.
// It counts a false positive per peer per window in which the counter did not advance. There is no receive path at
// all. One cron does everything: emission, observation, decision. It needs the backend's remote memory, so it runs over
// RDMA only. It is the paper's program on the current API.
//
//   c_fide_onesided_write <iface> rdma <hb_us> <check_us> <run_s> name=ip ...

#include "backends/remote_memory.h"
#include "fd_harness.h"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

using namespace commpass;

/** The landing slots each node takes: its counter is in the even one, and the odd one stays unused. The paper's runs
 * had this layout, from an arena whose odd slots were not 8-byte aligned. This arena starts every slot on a cache
 * line, and the layout is kept. */
constexpr std::size_t SLOTS_PER_NODE = 2;

/** One peer's check grid and change tracking, used by the one cron alone: the gap histogram's input and the decision
 * per window. */
struct PeerGrid {
  std::uint64_t grid_value{0};
  std::uint64_t grid_start{0};
  std::uint64_t seen_value{0};
  std::uint64_t last_change{0};

  /** Takes the peer's counter as observed at `now`. A change feeds the gap histogram. A full check window without an
   * advance is one false positive, and the window then advances. */
  void observe(std::uint64_t seen, std::uint64_t now, std::int64_t check_ns,
               std::atomic<std::uint64_t> &false_positives, cfd::GapHistogram &gaps) {
    if (seen != seen_value) {
      if (last_change != 0) {
        gaps.add(now - last_change);
      }
      last_change = now;
      seen_value = seen;
    }

    if (grid_start == 0) {  // the first observation arms the grid
      grid_start = now;
      grid_value = seen;
      return;
    }

    while (std::cmp_greater_equal(now - grid_start, check_ns)) {
      if (seen == grid_value) {
        false_positives.fetch_add(1, std::memory_order_relaxed);
      }
      grid_value = seen;
      grid_start += static_cast<std::uint64_t>(check_ns);
    }
  }
};

/** Parses the command line, calls `init`, takes the backend's remote memory (RDMA), registers the one cron, starts
 * the run timer and calls `run()`. */
int main(int argc, char **argv) {
  examples::args::register_example_backends();
  const cfd::Args args = cfd::parse_args(argc, argv, "check_us", true);
  const auto isolation = cfd::isolation_from_env();
  Commpass instance = Commpass::init(args.iface, args.peers, cfd::options(args, isolation));

  backends::RemoteMemory *memory = instance.backend().remote_memory();
  if (memory == nullptr) {
    std::cerr << "one-sided heartbeats need RDMA; the resolved backend is "
              << backends::to_string(instance.backend_kind()) << '\n';
    return 1;
  }

  const std::uint32_t my_index = cfd::my_index(instance, args.peers);
  const std::uint32_t n = args.n;
  if (SLOTS_PER_NODE * n > memory->slots()) {
    std::cerr << "needs 2 slots/node; max " << (memory->slots() / SLOTS_PER_NODE) << " nodes\n";
    return 1;
  }

  const std::uint32_t links = n - 1;
  const std::int64_t check_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(args.window).count();
  cfd::log_config(instance, my_index, "fp_fide_passive", args, "check_us", links, isolation);

  // The peers' positions, in the order of the command line.
  std::vector<net::Position> peers;
  peers.reserve(n);
  for (std::uint32_t j = 0; j < n; ++j) {
    peers.push_back(instance.cluster().position(args.peers[j].first));
  }

  // The detector's state, held by the one cron and read by the run timer.
  const auto seq = std::make_shared<std::uint64_t>(0);
  const auto false_positives = std::make_shared<std::atomic<std::uint64_t>>(0);
  const auto gaps = std::make_shared<cfd::GapHistogram>();
  const auto grids = std::make_shared<std::vector<PeerGrid>>(n);  // per peer, used by the one cron alone

  instance.cron(args.heartbeat, async::Policy::HIGH_THROUGHPUT,
                [seq, false_positives, gaps, grids, my_index, check_ns, n, memory, peers] {
                  // Emit: my counter, written into slot 2*my_index of every peer.
                  std::uint64_t counter = ++*seq;  // not const: the typed write takes the value by reference to copy it
                  for (std::uint32_t j = 0; j < n; ++j) {
                    if (j != my_index) {
                      memory->write(peers[j], SLOTS_PER_NODE * my_index, counter);
                    }
                  }

                  // Observe and decide: the local copies of every peer's counter, each against its grid.
                  const std::uint64_t now = cfd::steady_ns();
                  for (std::uint32_t j = 0; j < n; ++j) {
                    if (j == my_index) {
                      continue;
                    }
                    const std::atomic_ref<std::uint64_t> copy(memory->buffer(SLOTS_PER_NODE * j).get<std::uint64_t>());
                    const std::uint64_t seen = copy.load(std::memory_order_relaxed);
                    if (seen != 0) {  // zero: peer j has not written yet
                      (*grids)[j].observe(seen, now, check_ns, *false_positives, *gaps);
                    }
                  }
                });

  cfd::run_timer_and_exit(false_positives, gaps, args, links, "fp_fide_passive", "check_us");
  // Nothing calls `stop()`, so `run()` serves until the run timer ends the process.
  instance.run();
  return 0;  // not reached
}
