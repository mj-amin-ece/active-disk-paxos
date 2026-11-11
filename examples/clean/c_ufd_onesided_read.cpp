// uFD-C, one-sided-read variant: uKharon's ring failure detector on commpass, as the uKharon paper describes it. The
// monitored node stores its counter locally and never touches the network. The monitor READs its predecessor's counter
// on a check grid and applies the freeze rule. The same value on two consecutive reads is a suspicion (here, one false
// positive, then re-arm). It needs the backend's remote memory, so it runs over RDMA only. It is the paper's program on
// the current API.
//
//   c_ufd_onesided_read <iface> rdma <hb_us> <check_us> <run_s> name=ip ...

#include "backends/remote_memory.h"
#include "fd_harness.h"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>

using namespace commpass;

/** The landing slots each node takes: its counter is in the even one, and the odd one stays unused. The paper's runs
 * had this layout, from an arena whose odd slots were not 8-byte aligned. This arena starts every slot on a cache
 * line, and the layout is kept. */
constexpr std::size_t SLOTS_PER_NODE = 2;

/** Parses the command line, calls `init`, takes the backend's remote memory (RDMA), registers the two crons, starts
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
    std::cerr << "ring needs 2 slots/node; max " << (memory->slots() / SLOTS_PER_NODE) << " nodes\n";
    return 1;
  }

  // The ring: this node reads its predecessor.
  const std::uint32_t predecessor_index = (my_index + n - 1) % n;
  const net::Position predecessor = instance.cluster().position(args.peers[predecessor_index].first);
  cfd::log_config(instance, my_index, "fp_pull", args, "check_us", 1, isolation);

  // The detector's state, held by the two crons and read by the run timer.
  const auto seq = std::make_shared<std::uint64_t>(0);
  const auto false_positives = std::make_shared<std::atomic<std::uint64_t>>(0);
  const auto gaps = std::make_shared<cfd::GapHistogram>();
  // My counter is in my slot 2*my_index. A READ of the predecessor's counter lands in my slot 2*predecessor_index.
  const std::atomic_ref<std::uint64_t> my_counter(memory->buffer(SLOTS_PER_NODE * my_index).get<std::uint64_t>());
  const std::atomic_ref<std::uint64_t> pulled(memory->buffer(SLOTS_PER_NODE * predecessor_index).get<std::uint64_t>());
  const auto prev_read = std::make_shared<std::uint64_t>(0);
  const auto last_change = std::make_shared<std::uint64_t>(0);

  // Emit: a local store of my counter, on its own period. Both crons run on the loop thread, so a READ in flight
  // delays a store by up to its round trip.
  instance.cron(args.heartbeat, async::Policy::HIGH_THROUGHPUT,
                [seq, my_counter] { my_counter.store(++*seq, std::memory_order_relaxed); });

  // Observe and decide: one one-sided READ of the predecessor's counter per check period; the same value twice is one
  // false positive, then re-arm.
  instance.cron(args.window, async::Policy::HIGH_THROUGHPUT,
                [false_positives, gaps, prev_read, last_change, pulled, predecessor_index, memory, predecessor] {
                  memory->read(predecessor, SLOTS_PER_NODE * predecessor_index, SLOTS_PER_NODE * predecessor_index,
                               sizeof(std::uint64_t));
                  const std::uint64_t seen = pulled.load(std::memory_order_relaxed);
                  if (seen == 0) {
                    return;  // the predecessor has not stored yet
                  }
                  if (seen == *prev_read) {
                    false_positives->fetch_add(1, std::memory_order_relaxed);
                  } else {
                    const std::uint64_t changed_at = cfd::steady_ns();
                    if (*last_change != 0) {
                      gaps->add(changed_at - *last_change);
                    }
                    *last_change = changed_at;
                  }
                  *prev_read = seen;
                });

  cfd::run_timer_and_exit(false_positives, gaps, args, 1, "fp_pull", "check_us");
  // Nothing calls `stop()`, so `run()` serves until the run timer ends the process.
  instance.run();
  return 0;  // not reached
}
