#include "args.h"
#include "backends/backend.h"
#include "commpass.h"
#include "fatal.h"
#include "utils/error.h"
#include "vr_core.h"
#include "vr_replica.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

/*
 * vr: the normal case of Multi-Paxos / Viewstamped Replication and its view change, written on the paper's routines,
 * with f = (replicas-1)/2. It is the paper's replication benchmark over UDP / AF_XDP / RDMA: one program, the measured
 * configurations as flags.
 * - The primary multicasts its PREPAREs where the backend has a group: RDMA's hardware group, UDP's configured
 *   multicast group. Where the backend's multicast is a broadcast, it sends them to the backups in a loop instead.
 * - The primary tallies the PREPARE_OKs through the keyed quorum.
 * - The backups answer through ack and keep a timeout that the primary's messages re-arm.
 * - When that timeout expires, the view change starts. The backups elect the primary of view + 1 through the keyed
 *   quorums and merge their logs by the VR rule (`vr_replica.h`).
 *
 * The first <replicas> peers are the replicas (the first is the primary of view 0). Every later peer is a client node
 * running <load> logical clients. Run, with the same line on every node: `vr [--log] [--execute-replicas]
 * [--commit-broadcast] [--unicast] [--multicast] [--view-timeout-ms N] <iface> <backend> <requests> <load>
 * <retransmit_ms> <replicas> name=ip name=ip ...`. Each client node prints one `VR-RESULT` line. A view change is a
 * log line at WARNING on the replicas and on the client. A run that kills a replica is checked on those lines.
 */

// The configurations, which realise algos/vr-multipaxos/vr_failfree.pseudo:
//
// - No flags: the lean VR. A fixed OpSlot window on the primary, commit_number piggybacked on every PREPARE; the
//   backups ack and keep nothing but a reorder buffer.
// - `--log`: adds a real log on the primary, in the style of Electrode. The op payload is deep-copied per
//   request, the way Electrode's Log::Append stores it. Each commit "executes" into a growing `applied` vector.
// - `--execute-replicas`: every backup also appends each accepted op to its own log and applies committed ops too. In
//   Electrode: Log::Append in HandlePrepare, CommitUpTo->Execute on every follower.
// - `--commit-broadcast`: the primary also sends an explicit COMMIT to every backup whenever the commit point advances,
//   in addition to the piggybacked commit_number. In Electrode: SendMessageToAll(Commit) after CommitUpTo. It is the
//   one extra message on the leader's path: 2f sends per request.
// - `--unicast`: the primary sends its PREPAREs and COMMITs to the backups in a loop on every backend. It is the
//   control for the multicast measurement.
// - `--multicast`: the primary sends each as one multicast on every backend. It measures the cost of a broadcast
//   where the backend has no group.
//
// Without either of the last two flags the backend decides (vr::primary_multicasts). The primary multicasts where
// the multicast reaches the members alone: RDMA's hardware group, UDP's configured multicast group. It loops where
// the multicast is a broadcast every node receives and drops: UDP without a group, AF_XDP.
//
// "Electrode-equal" is `--log --execute-replicas --commit-broadcast`. The attribution run that keeps log+execute
// everywhere but drops the broadcast is `--log --execute-replicas`. Measured in the paper:
// - The log and execute on the backups cost about nothing (the backups have slack).
// - The COMMIT broadcast alone costs 25-40% wherever the leader is send-bound.
// - The primary's real log costs about 14% on the cache-bound RDMA leader and about 0 when the run has slack.

using namespace commpass;
using commpass::backends::Kind;

namespace {
/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE =
    " [--log] [--execute-replicas] [--commit-broadcast] [--unicast] [--multicast] [--view-timeout-ms N] <iface> <backend> <requests> <load> <retransmit_ms> <replicas>"
    " name=ip name=ip ... (the first <replicas> peers are replicas, every later peer is a client node)\n";

/** The positional words after the flags, as offsets from the first. */
enum Word : int { IFACE = 0, BACKEND = 1, REQUESTS = 2, LOAD = 3, RETRANSMIT_MS = 4, REPLICAS = 5, PEERS = 6 };

/** The fewest replicas: odd, so f = (replicas - 1) / 2 is whole and at least 1. */
constexpr std::size_t MIN_REPLICAS = 3;

/** A command line the program refuses after the parse: the message, printed without the usage line. */
struct Refused : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/**
 * Parses the command line (the flags, the six positionals, the peers), then checks its shape. `--view-timeout-ms N` is
 * among the flags: the backups' silence bound, 2000 by default. A bad flag raises `std::invalid_argument` and a bad
 * positional `examples::args::Usage`: both are printed with the usage line. A shape the program cannot run raises
 * `Refused`, printed alone.
 */
vr::Config parse(int argc, char *const *argv) {
  vr::Config config;

  // --view-timeout-ms N anywhere among the leading flags: taken out before the flag parser sees the rest.
  std::vector<char *> words;
  for (int i = 1; i < argc; ++i) {
    if (std::string_view(argv[i]) == "--view-timeout-ms" && i + 1 < argc) {
      config.view_timeout = std::chrono::milliseconds(examples::args::parse_count(argv[++i], "view-timeout-ms", 1));
    } else {
      words.push_back(argv[i]);
    }
  }

  const std::span<char *const> all(words);
  std::size_t first = 0;
  config.flags = vr::parse_flags(all, first);
  if (words.size() < first + PEERS + 1) {
    throw examples::args::Usage("missing words after the flags");
  }

  // The positionals, as offsets from the first word after the flags.
  const auto word = [&](int offset) {
    return words[first + static_cast<std::size_t>(offset)];
  };
  config.iface = word(IFACE);
  config.backend = examples::args::parse_backend(word(BACKEND));
  config.peers = examples::args::parse_peers(all.subspan(first + PEERS), 0);
  config.requests = examples::args::parse_count(word(REQUESTS), "requests");
  config.load = static_cast<std::uint32_t>(examples::args::parse_count(word(LOAD), "load"));
  config.retransmit_ms = static_cast<std::uint32_t>(examples::args::parse_count(word(RETRANSMIT_MS), "retransmit_ms"));
  config.replicas = examples::args::parse_count(word(REPLICAS), "replicas");

  // The shape the program can run: an odd replica count, a client peer, a load the client table holds.
  const std::size_t peer_count = config.peers.size();
  if (config.replicas < MIN_REPLICAS || config.replicas % 2 == 0) {
    throw Refused("replicas must be odd and >= 3 (got " + std::to_string(config.replicas) + ")");
  }
  if (peer_count < config.replicas + 1) {
    throw Refused("need the " + std::to_string(config.replicas) + " replicas plus >=1 client peer (got "
                  + std::to_string(peer_count) + " peers)");
  }
  // Multi-node load generation: every peer past the replicas is a client node running `load` logical clients. Node k
  // owns the ids [k*load, (k+1)*load).
  config.n_clients = static_cast<std::uint32_t>(peer_count - config.replicas);
  if (config.load == 0 || static_cast<std::size_t>(config.n_clients) * config.load > vr::MAX_CLIENTS) {
    throw Refused("clients x load must be 1.." + std::to_string(vr::MAX_CLIENTS) + " (got "
                  + std::to_string(config.n_clients) + " x " + std::to_string(config.load) + ")");
  }
  config.min_votes = static_cast<unsigned>((config.replicas - 1) / 2);
  if (config.requests > UINT32_MAX) {
    throw Refused("requests must fit in uint32 (<= " + std::to_string(UINT32_MAX) + ")");
  }

  return config;
}

/** Builds the instance's options: the backend asked for, and the three benchmark knobs read from the environment. */
Commpass::Options options_from_env(std::optional<Kind> backend) {
  Commpass::Options options{.backend = backend};

  // AFXDP_UMEM_FRAMES deepens the AF_XDP receive provisioning (Options::afxdp_umem_frames) without a word on the
  // command line.
  if (const char *env = std::getenv("AFXDP_UMEM_FRAMES")) {
    try {
      options.afxdp_umem_frames = std::stoi(env);
    } catch (const std::exception &) {
      std::cerr << "AFXDP_UMEM_FRAMES must be a number, got: " << env << '\n';
      std::exit(1);
    }
  }

  // COMMPASS_RDMA_MULTICAST=off forces the RDMA unicast fan-out for the broadcast, as in `fd`. It attributes the cost
  // of a group.
  if (const char *env = std::getenv("COMMPASS_RDMA_MULTICAST"); env != nullptr && std::string_view(env) == "off") {
    options.rdma_multicast = backends::RdmaMulticast::OFF;
  }

  // COMMPASS_UDP_MULTICAST_GROUP=239.255.13.254 gives the UDP backend a group to join. The primary then multicasts by
  // default on UDP too.
  options.udp_multicast_group = examples::args::udp_multicast_group_from_env();
  return options;
}
}  // namespace

/** Parses the command line, calls `init` and prints the banner. The node's position in the peer list then gives its
 * role: it runs a client node, or a replica (the first is view 0's primary). */
int main(int argc, char **argv) {  // NOLINT(misc-const-correctness): the signature the language gives main
  // The example backends are registered before the first init.
  examples::args::register_example_backends();
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);

  vr::Config config;
  try {
    config = parse(argc, argv);
  } catch (const Refused &e) {
    std::cerr << e.what() << '\n';
    return 1;
  } catch (const std::exception &e) {  // a bad flag (std::invalid_argument) or a bad positional (Usage)
    std::cerr << e.what() << "\nusage: " << argv[0] << USAGE;
    return 1;
  }

  try {
    Commpass instance = Commpass::init(config.iface, config.peers, options_from_env(config.backend));
    const std::string my_name = instance.local_system().name();
    // The banner names the configuration, so a saved log shows what ran.
    std::cout << my_name << ": backend " << backends::to_string(instance.backend_kind())
              << " flags=" << vr::flag_string(config.flags) << '\n';

    std::size_t my_index = 0;
    try {
      my_index = examples::args::index_of(config.peers, my_name);
    } catch (const examples::args::Usage &) {
      std::cerr << my_name << ": not in the peer list\n";
      return 1;
    }

    if (my_index >= config.replicas) {
      vr::ClientNode client(instance, config, static_cast<std::uint32_t>(my_index - config.replicas));
      return client.run();
    }
    vr::Replica replica(instance, config, my_index);
    return replica.run();
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
