// VR-C: the paper's replication benchmark on the current API (c_vr.h, the protocol). The first `replicas` peers are
// the replicas, the first of them the primary. Every later peer is a client node driving a closed loop of `load`
// logical clients. A client node prints one `VR-RESULT` line (docs/internal/reference/records.md).
//
//   c_vr <iface> <backend> <requests> <load> <retransmit_ms> <replicas> name=ip ...

#include "c_vr.h"

#include "vr_harness.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

using namespace commpass;

/** Parses the command line and calls `init`. The node's position in the peer list gives its role: a replica serves, a
 * client node runs its closed loop and prints its result line. */
int main(int argc, char **argv) {
  examples::args::register_example_backends();
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  const cvrh::Args args = cvrh::parse_args(argc, argv, cvr::MAX_CLIENTS);
  Commpass instance = Commpass::init(args.iface, args.peers, cvrh::options(args));
  const std::size_t my_index = cvrh::my_index(instance, args.peers);
  const cvr::Config config{.peers = args.peers,
                           .requests = args.requests,
                           .load = args.load,
                           .retransmit = std::chrono::milliseconds(args.retransmit_ms),
                           .replicas = args.replicas};

  // A replica serves until its process is killed: nothing calls `stop()`.
  if (my_index < args.replicas) {
    const cvr::Replica replica(instance, config, my_index);
    instance.run();
    return 0;
  }

  // A client node drives its closed loop until every request is answered.
  cvr::ClientNode client(instance, config, static_cast<std::uint32_t>(my_index - args.replicas));
  std::thread watchdog = cvrh::watchdog(client.completed_counter(), args.requests);
  std::this_thread::sleep_for(std::chrono::seconds(2));  // let the replicas reach their loops
  client.begin();
  while (client.completed() < args.requests) {
    (void) instance.step(std::chrono::milliseconds(1));
    client.scan_retransmissions();
  }

  const double seconds = client.elapsed();
  watchdog.join();
  cvrh::print_result(instance.backend_kind(), args, static_cast<std::uint32_t>(my_index - args.replicas), seconds,
                     client.rtts());
  return 0;
}
