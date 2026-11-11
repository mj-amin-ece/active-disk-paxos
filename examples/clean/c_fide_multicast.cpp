// FiDe-C, multicast variant: FiDe's all-to-all failure detector on commpass with one multicast per heartbeat period.
// The backend's `multicast` decides its form. RDMA takes a hardware group over RoCE and the unicast loop over native
// InfiniBand. UDP takes the limited broadcast or a group, and AF_XDP a link-layer broadcast frame. Every node monitors
// the other n-1 with a per-peer deadline that re-arms on each arrival. Emission, observation and decision are one
// routine each. This is the paper's false-positive probe. It counts and re-arms instead of suspecting, so a steady run
// yields the FP rate per monitored link. It is the paper's program on the current API.
//
//   c_fide_multicast <iface> <backend> <hb_us> <timeout_us> <run_s> name=ip ...

#include "fd_harness.h"
#include "fd_rules.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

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

constexpr std::uint8_t HEARTBEAT = 1;                          // the `type` of a heartbeat, which the receive matches
constexpr auto DECIDE_PERIOD = std::chrono::microseconds(10);  // the decision grid: finer than any timeout swept

/** Parses the command line, calls `init`, registers the three routines, starts the run timer and calls `run()`. */
int main(int argc, char **argv) {
  examples::args::register_example_backends();
  const cfd::Args args = cfd::parse_args(argc, argv, "timeout_us", false);
  const auto isolation = cfd::isolation_from_env();
  Commpass instance = Commpass::init(args.iface, args.peers, cfd::options(args, isolation));
  auto &backend = instance.backend();

  const std::uint32_t my_index = cfd::my_index(instance, args.peers);
  const std::uint32_t n = args.n;
  const std::uint32_t links = n - 1;  // this node monitors every other node
  cfd::log_config(instance, my_index, "fide_mcast_fp", args, "timeout_us", links, isolation);

  // The detector's state, held by the routines and read by the run timer.
  const auto seq = std::make_shared<std::uint64_t>(0);
  const auto last_heartbeat = std::make_shared<std::vector<std::atomic<std::int64_t>>>(n);  // per peer, steady ns
  const auto false_positives = std::make_shared<std::atomic<std::uint64_t>>(0);
  const auto gaps = std::make_shared<cfd::GapHistogram>();

  // Emit: one multicast per period. This cron is the only sender, and its policy keeps the loop spinning.
  instance.cron(args.heartbeat, async::Policy::HIGH_THROUGHPUT, [seq, my_index, &backend] {
    Heartbeat beat{.type = HEARTBEAT,
                   .node_index = my_index,
                   .counter = ++*seq,
                   .t0_real = 0,
                   .t0_steady = 0,
                   .t_peer_real = 0};
    (void) backend.multicast(beat);
  });

  // Observe: stamp the arrival of the sender's heartbeat.
  instance.receive<Heartbeat>([](net::Position, const Heartbeat &message) { return message.type == HEARTBEAT; },
                              [last_heartbeat, gaps, n](net::Position, Heartbeat &message) {
                                if (message.node_index >= n) {
                                  return;
                                }
                                const auto now = static_cast<std::int64_t>(cfd::steady_ns());
                                const std::int64_t prev =
                                    (*last_heartbeat)[message.node_index].load(std::memory_order_relaxed);
                                if (prev != 0) {
                                  gaps->add(static_cast<std::uint64_t>(now - prev));
                                }
                                (*last_heartbeat)[message.node_index].store(now, std::memory_order_relaxed);
                              });

  // Decide: a full timeout past a peer's last heartbeat is one false positive; the peer's window then advances, so a
  // longer silence counts as several.
  const std::int64_t timeout_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(args.window).count();
  const auto window_end = std::make_shared<std::vector<std::int64_t>>(n, 0);
  instance.cron(DECIDE_PERIOD, async::Policy::HIGH_THROUGHPUT,
                [false_positives, last_heartbeat, window_end, timeout_ns, my_index, n] {
                  const auto now = static_cast<std::int64_t>(cfd::steady_ns());
                  for (std::uint32_t j = 0; j < n; ++j) {
                    if (j == my_index) {
                      continue;
                    }
                    const std::int64_t last = (*last_heartbeat)[j].load(std::memory_order_relaxed);
                    if (last == 0) {
                      continue;  // no heartbeat from j yet
                    }
                    false_positives->fetch_add(cfd::windows_elapsed(last, now, timeout_ns, (*window_end)[j]),
                                               std::memory_order_relaxed);
                  }
                });

  cfd::run_timer_and_exit(false_positives, gaps, args, links, "fide_mcast_fp", "timeout_us");
  // Nothing calls `stop()`, so `run()` serves until the run timer ends the process.
  instance.run();
  return 0;  // not reached
}
