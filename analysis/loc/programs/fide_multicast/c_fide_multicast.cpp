// FiDe-C, multicast variant: FiDe's all-to-all failure detector on commpass
// with ONE hardware multicast per heartbeat period (an RDMA UD group; the
// subnet broadcast over UDP; a link-layer broadcast frame over AF_XDP). Every
// node monitors the other n-1 with a per-peer deadline that re-arms on each
// arrival. Emission, observation and decision are one action each. This is
// the paper's false-positive probe: it counts and re-arms instead of
// suspecting, so a steady run yields the FP rate per monitored link.
//
//   c_fide_multicast <iface> <backend> <hb_us> <timeout_us> <run_s> name=ip ...
#include "../fd_harness.h"

#include <vector>

using namespace commpass;
using commpass::system::RemoteSystem;

enum class MsgType : std::uint8_t { HEARTBEAT = 1 };

// The wire format of the measured binary; the last three fields serve the
// clock-probe variant and travel as zeros here.
struct Heartbeat {
  MsgType type;
  std::uint32_t node_index;
  std::uint64_t counter;
  std::uint64_t t0_real;
  std::uint64_t t0_steady;
  std::uint64_t t_peer_real;
};

int main(int argc, char **argv) {
  const fd::Args a = fd::parse_args(argc, argv, "timeout_us", false);
  const auto isolation = fd::parse_isolation_env();
  Commpass instance = Commpass::init(a.iface, a.peers, fd::options(a, isolation));
  auto &backend = instance.backend();
  const std::uint32_t me = fd::my_index(instance, a.peers);
  const std::uint32_t n = a.n;
  const std::uint32_t links = n - 1;// this node monitors every other node
  fd::log_config(instance.local_system().name(), me, n, "fide_mcast_fp", a, "timeout_us", links, isolation, instance.protocol());

  auto seq = std::make_shared<std::uint64_t>(0);
  auto last_hb = std::make_shared<std::vector<std::atomic<std::int64_t>>>(n);// per peer, steady ns
  auto fp = std::make_shared<std::atomic<std::uint64_t>>(0);
  auto gaps = std::make_shared<fd::GapHistogram>();

  // Emit: one multicast per period. Sole sender, busy-wait.
  instance.cron(a.hb, async::Policy::HighThroughput, [seq, me, &backend] {
    Heartbeat hb{.type = MsgType::HEARTBEAT, .node_index = me, .counter = ++*seq, .t0_real = 0, .t0_steady = 0, .t_peer_real = 0};
    backend.multicast(hb);
  });

  // Observe: stamp the sender's arrival.
  instance.receive<Heartbeat>(
      [](const RemoteSystem &, const Heartbeat &m) { return m.type == MsgType::HEARTBEAT; },
      [last_hb, gaps, n](const RemoteSystem &, Heartbeat &m) {
        if (m.node_index >= n) return;
        const auto now = static_cast<std::int64_t>(fd::steady_ns());
        const std::int64_t prev = (*last_hb)[m.node_index].load(std::memory_order_relaxed);
        if (prev != 0) gaps->add(static_cast<std::uint64_t>(now - prev));
        (*last_hb)[m.node_index].store(now, std::memory_order_relaxed);
      });

  // Decide: a full timeout past a peer's last heartbeat is one false positive;
  // the peer's window then advances, so a longer silence counts as several.
  const std::int64_t timeout_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(a.x).count();
  auto window_end = std::make_shared<std::vector<std::int64_t>>(n, 0);
  instance.cron(std::chrono::microseconds(10), async::Policy::HighThroughput, [fp, last_hb, window_end, timeout_ns, me, n] {
    const auto now = static_cast<std::int64_t>(fd::steady_ns());
    for (std::uint32_t j = 0; j < n; ++j) {
      if (j == me) continue;
      const std::int64_t hb = (*last_hb)[j].load(std::memory_order_relaxed);
      if (hb == 0) continue;// no heartbeat from j yet
      const std::int64_t armed = std::max(hb, (*window_end)[j]);
      if (now - armed >= timeout_ns) {
        fp->fetch_add(1, std::memory_order_relaxed);
        (*window_end)[j] = armed + timeout_ns;
      }
    }
  });

  fd::run_timer_and_exit(fp, gaps, a, links, "fide_mcast_fp", "timeout_us");
  instance.run();
  __builtin_unreachable();
}
