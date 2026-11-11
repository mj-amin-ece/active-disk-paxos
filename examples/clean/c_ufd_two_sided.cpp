// uFD-C, two-sided variant: uKharon's ring failure detector on commpass with message heartbeats, the message-passing
// twin of the one-sided-read variant. Each node sends its counter to its successor. The monitor evaluates the freeze
// rule on a check grid: no advance since the last check is a suspicion (here, one false positive, then re-arm). It runs
// over every backend. It is the paper's program on the current API: a cron emits, a receive observes, a cron decides.
//
//   c_ufd_two_sided <iface> <backend> <hb_us> <check_us> <run_s> name=ip ...

#include "fd_harness.h"
#include "fd_rules.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>

using namespace commpass;

/** The heartbeat on the wire, in the layout of the full example's message (`ukharon::UkharonMessage`). The last three
 * fields serve that program's clock probe and travel as zeros here. */
struct Heartbeat {
  std::uint8_t type;
  std::uint32_t node_index;
  std::uint64_t counter;
  std::uint64_t t0_real;
  std::uint64_t t0_steady;
  std::uint64_t t_peer_real;
};

constexpr std::uint8_t HEARTBEAT = 1;  // the `type` of a heartbeat, which the receive matches

/** Parses the command line, calls `init`, finds the ring's neighbours, registers the three routines, starts the run
 * timer and calls `run()`. */
int main(int argc, char **argv) {
  examples::args::register_example_backends();
  const cfd::Args args = cfd::parse_args(argc, argv, "check_us", false);
  const auto isolation = cfd::isolation_from_env();
  Commpass instance = Commpass::init(args.iface, args.peers, cfd::options(args, isolation));
  auto &backend = instance.backend();

  // The ring: this node hears its predecessor and sends to its successor.
  const std::uint32_t my_index = cfd::my_index(instance, args.peers);
  const std::uint32_t n = args.n;
  const std::uint32_t predecessor_index = (my_index + n - 1) % n;
  const net::Position successor = instance.cluster().position(args.peers[(my_index + 1) % n].first);
  cfd::log_config(instance, my_index, "fp_poll", args, "check_us", 1, isolation);

  // The detector's state, held by the routines and read by the run timer.
  const auto ring = std::make_shared<cfd::Ring>();
  const auto false_positives = std::make_shared<std::atomic<std::uint64_t>>(0);
  const auto gaps = std::make_shared<cfd::GapHistogram>();
  const auto last_change = std::make_shared<std::uint64_t>(0);

  // Emit: a heartbeat to the successor. This cron is the only sender, and its policy keeps the loop spinning.
  instance.cron(args.heartbeat, async::Policy::HIGH_THROUGHPUT, [ring, my_index, &backend, successor] {
    Heartbeat beat{.type = HEARTBEAT,
                   .node_index = my_index,
                   .counter = ++ring->my_heartbeat,
                   .t0_real = 0,
                   .t0_steady = 0,
                   .t_peer_real = 0};
    (void) backend.send(successor, beat);
  });

  // Observe: keep the highest counter heard from the predecessor, so a reordered heartbeat does not move it back.
  instance.receive<Heartbeat>([](net::Position, const Heartbeat &message) { return message.type == HEARTBEAT; },
                              [ring, predecessor_index](net::Position, Heartbeat &message) {
                                if (message.node_index != predecessor_index) {
                                  return;
                                }
                                ring->predecessor_heartbeat = std::max(ring->predecessor_heartbeat, message.counter);
                              });

  // Decide: the freeze rule on the check grid, counting instead of suspecting.
  instance.cron(args.window, async::Policy::HIGH_THROUGHPUT, [ring, false_positives, gaps, last_change] {
    if (ring->predecessor_heartbeat == 0) {
      return;  // no heartbeat heard yet
    }
    if (cfd::predecessor_frozen(*ring)) {
      false_positives->fetch_add(1, std::memory_order_relaxed);
    } else {
      const std::uint64_t changed_at = cfd::steady_ns();
      if (*last_change != 0) {
        gaps->add(changed_at - *last_change);
      }
      *last_change = changed_at;
    }
  });

  cfd::run_timer_and_exit(false_positives, gaps, args, 1, "fp_poll", "check_us");
  // Nothing calls `stop()`, so `run()` serves until the run timer ends the process.
  instance.run();
  return 0;  // not reached
}
