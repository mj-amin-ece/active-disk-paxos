// uFD-C, one-sided-read variant: uKharon's ring failure detector on commpass
// in its paper-exact form. The monitored node STORES its counter locally and
// never touches the network; the monitor READs its predecessor's counter on a
// check grid and applies the freeze rule (the same value on two consecutive
// reads is a suspicion; here, one false positive, then re-arm). RDMA only.
//
//   c_ufd_onesided_read <iface> rdma <hb_us> <check_us> <run_s> name=ip ...
#include "../fd_harness.h"
#include "mem/buffered_arena.h"

using namespace commpass;
using commpass::system::RemoteSystem;

int main(int argc, char **argv) {
  const fd::Args a = fd::parse_args(argc, argv, "check_us", true);
  if (2 * a.n > mem::BufferedArena::PASSIVE_BUFFERS) {
    std::cerr << "ring needs 2 slots/node; max " << (mem::BufferedArena::PASSIVE_BUFFERS / 2) << " nodes\n";
    return 1;
  }
  const auto isolation = fd::parse_isolation_env();
  Commpass instance = Commpass::init(a.iface, a.peers, fd::options(a, isolation));
  if (instance.protocol() != net::CommunicationMethod::RDMA) {
    std::cerr << "one-sided heartbeats need RDMA; resolved backend is " << net::to_string(instance.protocol()) << '\n';
    return 1;
  }
  auto &backend = instance.backend();
  const std::uint32_t me = fd::my_index(instance, a.peers);
  const std::uint32_t n = a.n;
  const std::uint32_t pred = (me + n - 1) % n;
  const RemoteSystem &predecessor = instance.cluster().remote(a.peers[pred].first);
  fd::log_config(instance.local_system().name(), me, n, "fp_pull", a, "check_us", 1, isolation, instance.protocol());

  auto seq = std::make_shared<std::uint64_t>(0);
  auto fp = std::make_shared<std::atomic<std::uint64_t>>(0);
  auto gaps = std::make_shared<fd::GapHistogram>();
  // My counter lives in my own slot 2*me; the predecessor's reads land in slot 2*pred.
  const std::atomic_ref<std::uint64_t> my_counter(backend.get_passive_buffer(2UL * me).get<std::uint64_t>());
  const std::atomic_ref<std::uint64_t> pulled(backend.get_passive_buffer(2UL * pred).get<std::uint64_t>());
  auto prev_read = std::make_shared<std::uint64_t>(0);
  auto last_change = std::make_shared<std::uint64_t>(0);

  // Emit: a local store of my counter, decoupled from the monitor so a
  // blocking READ can never stall my own heartbeat.
  instance.cron(a.hb, async::Policy::HighThroughput, [seq, my_counter] {
    my_counter.store(++*seq, std::memory_order_relaxed);
  });

  // Observe and decide: one one-sided READ of the predecessor's counter per
  // check period; the same value twice is one false positive, then re-arm.
  instance.cron(a.x, async::Policy::HighThroughput, [fp, gaps, prev_read, last_change, pulled, pred, &backend, &predecessor] {
    backend.read_passive(predecessor, 2UL * pred, 2UL * pred, sizeof(std::uint64_t));
    const std::uint64_t seen = pulled.load(std::memory_order_relaxed);
    if (seen == 0) return;// the predecessor has not stored yet
    if (seen == *prev_read) {
      fp->fetch_add(1, std::memory_order_relaxed);
    } else {
      const std::uint64_t t = fd::steady_ns();
      if (*last_change != 0) gaps->add(t - *last_change);
      *last_change = t;
    }
    *prev_read = seen;
  });

  fd::run_timer_and_exit(fp, gaps, a, 1, "fp_pull", "check_us");
  instance.run();
  __builtin_unreachable();
}
