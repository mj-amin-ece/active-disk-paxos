// uFD-C, two-sided variant: uKharon's ring failure detector on commpass with
// message heartbeats, the message-passing twin of the one-sided-read variant.
// Each node sends its counter to its successor; the monitor evaluates the
// freeze rule on a check grid (no advance since the last check is a
// suspicion; here, one false positive, then re-arm). Runs over every backend.
//
//   c_ufd_two_sided <iface> <backend> <hb_us> <check_us> <run_s> name=ip ...
#include "../fd_harness.h"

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

// The ring state: our counter, the predecessor's, and its snapshot at the
// last check. Each field has a single writer (the two crons and the receive
// action touch distinct fields), so no atomics are needed.
struct Ring {
  std::uint64_t my_hb{0};
  std::uint64_t predecessor_hb{0};
  std::uint64_t predecessor_hb_prev{0};
};

// The freeze rule: true (suspect) when the counter did not advance since the
// last check; otherwise snapshot it.
inline bool predecessor_frozen(Ring &s) noexcept {
  if (s.predecessor_hb == s.predecessor_hb_prev) return true;
  s.predecessor_hb_prev = s.predecessor_hb;
  return false;
}

int main(int argc, char **argv) {
  const fd::Args a = fd::parse_args(argc, argv, "check_us", false);
  const auto isolation = fd::parse_isolation_env();
  Commpass instance = Commpass::init(a.iface, a.peers, fd::options(a, isolation));
  auto &backend = instance.backend();
  const std::uint32_t me = fd::my_index(instance, a.peers);
  const std::uint32_t n = a.n;
  const std::uint32_t succ = (me + 1) % n;
  const std::uint32_t pred = (me + n - 1) % n;
  const RemoteSystem &successor = instance.cluster().remote(a.peers[succ].first);
  fd::log_config(instance.local_system().name(), me, n, "fp_poll", a, "check_us", 1, isolation, instance.protocol());

  auto ring = std::make_shared<Ring>();
  auto fp = std::make_shared<std::atomic<std::uint64_t>>(0);
  auto gaps = std::make_shared<fd::GapHistogram>();
  auto last_change = std::make_shared<std::uint64_t>(0);

  // Emit: a heartbeat to the successor. Sole sender, busy-wait.
  instance.cron(a.hb, async::Policy::HighThroughput, [ring, me, &backend, &successor] {
    Heartbeat hb{.type = MsgType::HEARTBEAT, .node_index = me, .counter = ++ring->my_hb, .t0_real = 0, .t0_steady = 0, .t_peer_real = 0};
    backend.send(successor, hb);
  });

  // Observe: the predecessor's counter advances (monotonic).
  instance.receive<Heartbeat>(
      [](const RemoteSystem &, const Heartbeat &m) { return m.type == MsgType::HEARTBEAT; },
      [ring, pred](const RemoteSystem &, Heartbeat &m) {
        if (m.node_index != pred) return;
        ring->predecessor_hb = std::max(ring->predecessor_hb, m.counter);
      });

  // Decide: the freeze rule on the check grid, counting instead of suspecting.
  instance.cron(a.x, async::Policy::HighThroughput, [ring, fp, gaps, last_change] {
    if (ring->predecessor_hb == 0) return;// no heartbeat heard yet
    if (predecessor_frozen(*ring)) {
      fp->fetch_add(1, std::memory_order_relaxed);
    } else {
      const std::uint64_t t = fd::steady_ns();
      if (*last_change != 0) gaps->add(t - *last_change);
      *last_change = t;
    }
  });

  fd::run_timer_and_exit(fp, gaps, a, 1, "fp_poll", "check_us");
  instance.run();
  __builtin_unreachable();
}
