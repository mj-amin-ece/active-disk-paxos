// FiDe-C, one-sided-write variant: FiDe's all-to-all failure detector on
// commpass with heartbeats that are one-sided WRITEs of a counter into every
// peer's memory. The monitor polls its LOCAL copies of the n-1 counters on a
// check grid and counts a false positive per peer per window in which the
// counter did not advance; there is no receive path at all. One cron does
// everything: emission, observation, decision. RDMA only.
//
//   c_fide_onesided_write <iface> rdma <hb_us> <check_us> <run_s> name=ip ...
#include "../fd_harness.h"
#include "mem/buffered_arena.h"

#include <vector>

using namespace commpass;

int main(int argc, char **argv) {
  const fd::Args a = fd::parse_args(argc, argv, "check_us", true);
  if (2 * a.n > mem::BufferedArena::PASSIVE_BUFFERS) {
    std::cerr << "needs 2 slots/node; max " << (mem::BufferedArena::PASSIVE_BUFFERS / 2) << " nodes\n";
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
  const std::uint32_t links = n - 1;
  const std::int64_t check_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(a.x).count();
  fd::log_config(instance.local_system().name(), me, n, "fp_fide_passive", a, "check_us", links, isolation, instance.protocol());

  auto seq = std::make_shared<std::uint64_t>(0);
  auto fp = std::make_shared<std::atomic<std::uint64_t>>(0);
  auto gaps = std::make_shared<fd::GapHistogram>();
  // Per-peer check grids and change tracking, all owned by the one cron thread.
  auto grid_val = std::make_shared<std::vector<std::uint64_t>>(n, 0);
  auto grid_start = std::make_shared<std::vector<std::uint64_t>>(n, 0);
  auto seen_val = std::make_shared<std::vector<std::uint64_t>>(n, 0);
  auto last_change = std::make_shared<std::vector<std::uint64_t>>(n, 0);

  instance.cron(a.hb, async::Policy::HighThroughput,
                [seq, fp, gaps, grid_val, grid_start, seen_val, last_change, me, check_ns, n, &backend, &instance, &a] {
                  // Emit: my counter, written into slot 2*me of every peer.
                  ++*seq;
                  for (std::uint32_t j = 0; j < n; ++j) {
                    if (j != me) backend.send_passive(instance.cluster().remote(a.peers[j].first), 2UL * me, *seq);
                  }
                  // Observe: the local copies of every peer's counter.
                  const std::uint64_t now = fd::steady_ns();
                  for (std::uint32_t j = 0; j < n; ++j) {
                    if (j == me) continue;
                    const std::atomic_ref<std::uint64_t> c(backend.get_passive_buffer(2UL * j).get<std::uint64_t>());
                    const std::uint64_t seen = c.load(std::memory_order_relaxed);
                    if (seen == 0) continue;// peer j has not written yet
                    if (seen != (*seen_val)[j]) {
                      const std::uint64_t t = fd::steady_ns();
                      if ((*last_change)[j] != 0) gaps->add(t - (*last_change)[j]);
                      (*last_change)[j] = t;
                      (*seen_val)[j] = seen;
                    }
                    // Decide: one false positive per check window without an advance.
                    if ((*grid_start)[j] == 0) {// first observation arms j's grid
                      (*grid_start)[j] = now;
                      (*grid_val)[j] = seen;
                      continue;
                    }
                    while (static_cast<std::int64_t>(now - (*grid_start)[j]) >= check_ns) {
                      if (seen == (*grid_val)[j]) fp->fetch_add(1, std::memory_order_relaxed);
                      (*grid_val)[j] = seen;
                      (*grid_start)[j] += static_cast<std::uint64_t>(check_ns);
                    }
                  }
                });

  fd::run_timer_and_exit(fp, gaps, a, links, "fp_fide_passive", "check_us");
  instance.run();
  __builtin_unreachable();
}
