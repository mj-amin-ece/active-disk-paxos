/*
 * primitives: the latency of each primitive, measured on its own. Three nodes run it: the first is the initiator, the
 * other two respond. The initiator times `ops` round trips of one primitive at a time:
 * - `send`: a send answered by a receive routine's send;
 * - `send_w8`: the same with eight in flight;
 * - `ack`: a send answered by the `ack` routine;
 * - `quorum`: a send to both responders, answered by their acks and counted by the keyed `quorum`;
 * - `ack_kernel` and `quorum_kernel`: the kernel-side twins, on a backend that offloads (the quorum's packet surfaces
 *   to a routine of the loop);
 * - `read`, `write` and `cas`: the one-sided verbs on a word of the first responder, on a backend with a one-sided
 *   plane (RDMA).
 *
 * Each primitive prints `PRIM-RESULT primitive=... backend=... power=... n=... p50_us=... p99_us=...`. One it could
 * not time prints `PRIM-SKIP`. `PRIM-DONE primitives=<k>` ends the run (the play waits for it). The responders serve
 * until reaped.
 *
 * Run: `primitives <iface> <udp|afxdp|rdma|auto> <ops> [--power auto|high|balanced|low] name=ip name=ip name=ip`.
 */

#include "args.h"
#include "backends/one_sided.h"
#include "bench.h"
#include "commpass.h"
#include "fatal.h"
#include "meta/condition.h"
#include "meta/update.h"
#include "utils/error.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/** The payload of the send round trip: echoed by a receive routine's send. */
struct Ping {
  std::uint64_t seq;
};

/** The payload of the windowed send round trips: its own type, so a sequence number restarting at zero meets no earlier
 * echo. */
struct WindowedPing {
  std::uint64_t seq;
};

/** The payload of the ack round trip: echoed by the ack routine. */
struct AckPing {
  std::uint64_t seq;
};

/** The payload of the quorum round trip: sent to both responders, acked by each, counted by the keyed quorum. */
struct Vote {
  std::uint64_t seq;
};

/**
 * The payload of the `ack_kernel` round trip: echoed by the first responder's kernel-side ack. The kernel-side
 * condition matches `mark`, the first field, as the kernel-side examples' conditions do. `padding` is sent as zero and
 * read by nothing.
 */
struct KernelPing {
  std::uint32_t mark;
  std::uint32_t padding;
  std::uint64_t seq;
};

/**
 * The payload of the `quorum_kernel` round trip, with the fields of `KernelPing`. Each responder acks it in the
 * kernel, and the initiator's kernel-side quorum counts the acks, one round per `seq`.
 */
struct KernelVote {
  std::uint32_t mark;
  std::uint32_t padding;
  std::uint64_t seq;
};

/**
 * The value the kernel-side conditions match in `mark`: a condition renders it into its text.
 */
constexpr std::uint32_t MARK = 3;

/** The quorums' threshold: both responders. */
constexpr std::size_t QUORUM_THRESHOLD = 2;

/** The rounds each quorum keeps open at once: far above the one round trip in flight. */
constexpr std::size_t QUORUM_ROUNDS = 64;

/** A primitive whose first round trip gets no answer within this is skipped. */
constexpr auto FIRST_REPLY_BUDGET = 2s;

/** A primitive that stalls this long after it started is cut short (a lost frame: no retransmission here). */
constexpr auto PROGRESS_BUDGET = 2s;

/** How many round trips `send_w8` keeps in flight. */
constexpr std::size_t WINDOW = 8;

/** The word of the first responder the one-sided verbs touch. */
constexpr std::size_t ONE_SIDED_WORD = 0;

/** The initiator and two responders. */
constexpr std::size_t PEERS = 3;

/** The interface's place in `argv`. */
constexpr int IFACE_ARGUMENT = 1;

/** The backend word's place in `argv`. */
constexpr int BACKEND_ARGUMENT = 2;

/** The operation count's place in `argv`. */
constexpr int OPS_ARGUMENT = 3;

/** The first optional word's place in `argv`: `--power <level>`, then the peers. */
constexpr int FIRST_OPTION_ARGUMENT = 4;

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE =
    " <iface> <udp|afxdp|rdma|auto> <ops> [--power auto|high|balanced|low] name=ip name=ip name=ip\n";

/** The command line, parsed and checked. */
struct Config {
  std::string iface;
  std::optional<backends::Kind> backend;
  std::uint64_t ops{0};
  std::string power{"balanced"};  ///< The `--power` word as given: the result lines carry it.
  Commpass::RemoteNodesList peers;
};

/**
 * Parses the words after the program's name: the interface, the backend, the operation count, `--power <level>` when
 * given, then the peers. Throws `examples::args::Usage` on a bad word or on another peer count than three.
 */
Config parse(int argc, char **argv) {
  Config config;
  config.iface = argv[IFACE_ARGUMENT];
  config.backend = examples::args::parse_backend(argv[BACKEND_ARGUMENT]);
  config.ops = examples::args::parse_count(argv[OPS_ARGUMENT], "ops", 1);
  int first = FIRST_OPTION_ARGUMENT;
  if (argc > first + 1 && std::string_view(argv[first]) == "--power") {
    config.power = argv[first + 1];
    (void) examples::args::parse_power(config.power);
    first += 2;
  }
  config.peers = examples::args::parse_peers(examples::args::words_from(argc, argv, first), PEERS);
  if (config.peers.size() != PEERS) {
    throw examples::args::Usage("primitives: exactly three peers (the initiator and two responders)");
  }
  return config;
}

/** Prints one primitive's `PRIM-RESULT` line from its sorted samples: their count and two percentiles. */
void print_result(std::string_view name, std::string_view backend, std::string_view power,
                  const std::vector<double> &sorted_samples) {
  std::cout << "PRIM-RESULT primitive=" << name << " backend=" << backend << " power=" << power
            << " n=" << sorted_samples.size() << " p50_us=" << bench::percentile(sorted_samples, bench::P50)
            << " p99_us=" << bench::percentile(sorted_samples, bench::P99) << '\n';
}

/** The initiator's timing loop: `ops` round trips, each started by `fire(seq)` and ended when `done(seq)` holds after a
 * step; the first one bounded. */
class Timer {
 public:
  /** A timer over `instance`; `backend` and `power` are the words its result lines carry. */
  Timer(Commpass &instance, std::string_view backend, std::string_view power, std::uint64_t ops)
      : m_instance(instance), m_backend(backend), m_power(power), m_ops(ops) {}

  /**
   * Times one primitive with `window` round trips in flight. It prints the samples' percentiles, or a skip when the
   * first answer never comes or the run stalls.
   * \return whether it was timed
   */
  bool run(const char *name, std::size_t window, const std::function<void(std::uint64_t)> &fire,
           const std::function<bool(std::uint64_t)> &done) {
    std::vector<double> samples;
    samples.reserve(m_ops);
    std::vector<std::chrono::steady_clock::time_point> started(window);
    std::uint64_t next = 0;
    std::uint64_t completed = 0;
    auto deadline = std::chrono::steady_clock::now() + FIRST_REPLY_BUDGET;

    // The first window of round trips.
    for (std::uint64_t i = 0; i < std::min<std::uint64_t>(window, m_ops); ++i) {
      started[i % window] = std::chrono::steady_clock::now();
      fire(next++);
    }

    while (completed < m_ops) {
      (void) m_instance.step(1ms);

      // Every round trip this step ended is sampled, and each starts the next one.
      bool progressed = false;
      while (completed < next && done(completed)) {
        samples.push_back(
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started[completed % window])
                .count());
        ++completed;
        progressed = true;
        if (next < m_ops) {
          started[next % window] = std::chrono::steady_clock::now();
          fire(next++);
        }
      }

      // The budget runs from the last progress: the first answer has its own.
      if (progressed) {
        deadline = std::chrono::steady_clock::now() + PROGRESS_BUDGET;
      } else if (std::chrono::steady_clock::now() > deadline) {
        if (completed == 0) {
          std::cout << "PRIM-SKIP primitive=" << name << " reason=no-reply\n";
          return false;
        }
        // A lost frame: the samples so far are not the primitive's.
        std::cout << "PRIM-SKIP primitive=" << name << " reason=stall completed=" << completed << '\n';
        return false;
      }
    }

    std::ranges::sort(samples);
    print_result(name, m_backend, m_power, samples);
    return true;
  }

 private:
  Commpass &m_instance;
  std::string m_backend;
  std::string m_power;
  std::uint64_t m_ops;
};

/** Times one one-sided verb and prints its line. The verb is a blocking call: the loop is not involved, so the samples
 * are the verb's own time. A verb is always timed. */
void time_verb(const char *name, std::string_view backend, std::string_view power, std::uint64_t ops,
               const std::function<void()> &verb) {
  std::vector<double> samples;
  samples.reserve(ops);
  for (std::uint64_t i = 0; i < ops; ++i) {
    const auto started_at = std::chrono::steady_clock::now();
    verb();
    samples.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started_at).count());
  }
  std::ranges::sort(samples);
  print_result(name, backend, power, samples);
}

/** Serves as a responder. It registers the echo by hand, the two acks, and the kernel-side acks where this node
 * offloads, then runs the loop until the node is reaped. */
void serve_as_responder(Commpass &instance) {
  backends::Backend &backend = instance.backend();
  const bool offloads = instance.is_kernel_action_supported();

  instance.receive<Ping>(std::true_type{},
                         [&backend](net::Position from, Ping &ping) { (void) backend.send(from, ping); });
  instance.receive<WindowedPing>(
      std::true_type{}, [&backend](net::Position from, WindowedPing &ping) { (void) backend.send(from, ping); });
  instance.ack<AckPing>(std::true_type{}, [](net::Position, AckPing &) {});
  instance.ack<Vote>(std::true_type{}, [](net::Position, Vote &) {});
  if (offloads) {
    // The kernel-side ack echoes the frame as it is: no update (the condition reads the mark).
    instance.ack_kernel<KernelPing>(meta::Condition("{} == {}", &KernelPing::mark, MARK),
                                    meta::Updates(std::initializer_list<meta::Update>{}));
    instance.ack_kernel<KernelVote>(meta::Condition("{} == {}", &KernelVote::mark, MARK),
                                    meta::Updates(std::initializer_list<meta::Update>{}));
  }

  instance.run();
}

/**
 * The initiator: its routines, then the primitives timed one at a time in the order of their lines. Every answer lands
 * in a routine that marks its sequence number done, and a timed round trip ends when its number is marked.
 */
class Initiator {
 public:
  /** The initiator of `instance`: the two responders by their place in the peer list, the timer over `config.ops`. */
  Initiator(Commpass &instance, const Config &config)
      : m_instance(instance), m_backend(instance.backend()),
        m_backend_name(backends::to_string(instance.backend_kind())), m_power(config.power), m_ops(config.ops),
        m_first_responder(instance.cluster().position(config.peers[1].first)),
        m_second_responder(instance.cluster().position(config.peers[2].first)),
        m_offloads(instance.is_kernel_action_supported()), m_timer(instance, m_backend_name, m_power, m_ops) {}

  /** Registers the routines, lets the responders settle, times each group of primitives, then prints `PRIM-DONE` with
   * the count of those timed. */
  void run() {
    register_routines();
    std::this_thread::sleep_for(2s);  // let the responders reach their loops
    time_user_space_primitives();
    time_kernel_side_primitives();
    time_one_sided_verbs();
    std::cout << "PRIM-DONE primitives=" << m_timed << '\n';
  }

 private:
  /** Registers the routines the answers land in, one per payload type, and the two quorums: the kernel-side one only
   * where this node offloads. */
  void register_routines() {
    m_instance.receive<Ping>(std::true_type{},
                             [this](net::Position, Ping &ping) { m_ping_done = std::max(m_ping_done, ping.seq + 1); });
    m_instance.receive<WindowedPing>(std::true_type{}, [this](net::Position, WindowedPing &ping) {
      m_windowed_ping_done = std::max(m_windowed_ping_done, ping.seq + 1);
    });
    m_instance.receive<AckPing>(
        std::true_type{}, [this](net::Position, AckPing &ping) { m_ack_done = std::max(m_ack_done, ping.seq + 1); });
    m_instance.receive<KernelPing>(std::true_type{}, [this](net::Position, KernelPing &ping) {
      m_kernel_ping_done = std::max(m_kernel_ping_done, ping.seq + 1);
    });

    m_instance.quorum<Vote>(
        QUORUM_THRESHOLD, [](const Vote &vote) { return vote.seq; }, std::true_type{},
        [this](net::Position, Vote &vote) { m_vote_done = std::max(m_vote_done, vote.seq + 1); }, QUORUM_ROUNDS);
    if (m_offloads) {
      m_kernel_quorum.emplace(
          m_instance.quorum_kernel<KernelVote>(QUORUM_THRESHOLD, meta::Expression("{}", &KernelVote::seq),
                                               meta::Condition("{} == {}", &KernelVote::mark, MARK),
                                               meta::Updates(std::initializer_list<meta::Update>{}), QUORUM_ROUNDS));
      m_instance.receive<KernelVote>(std::true_type{}, [this](net::Position, KernelVote &vote) {
        m_kernel_vote_done = std::max(m_kernel_vote_done, vote.seq + 1);
      });
    }
  }

  /** Times one round-trip primitive through the timer (\see Timer::run) and counts it when it was timed. */
  void time_round_trip(const char *name, std::size_t window, const std::function<void(std::uint64_t)> &fire,
                       const std::function<bool(std::uint64_t)> &done) {
    if (m_timer.run(name, window, fire, done)) {
      ++m_timed;
    }
  }

  /** Times one one-sided verb and counts it: a verb is always timed (\see time_verb). */
  void time_one_sided(const char *name, const std::function<void()> &verb) {
    time_verb(name, m_backend_name, m_power, m_ops, verb);
    ++m_timed;
  }

  /** Times `send`, `send_w8`, `ack` and `quorum`: the loop's routines, on every backend. */
  void time_user_space_primitives() {
    time_round_trip(
        "send", 1,
        [this](std::uint64_t seq) {
          Ping ping{seq};
          (void) m_backend.send(m_first_responder, ping);
        },
        [this](std::uint64_t seq) { return m_ping_done > seq; });

    time_round_trip(
        "send_w8", WINDOW,
        [this](std::uint64_t seq) {
          WindowedPing ping{seq};
          (void) m_backend.send(m_first_responder, ping);
        },
        [this](std::uint64_t seq) { return m_windowed_ping_done > seq; });

    time_round_trip(
        "ack", 1,
        [this](std::uint64_t seq) {
          AckPing ping{seq};
          (void) m_backend.send(m_first_responder, ping);
        },
        [this](std::uint64_t seq) { return m_ack_done > seq; });

    time_round_trip(
        "quorum", 1,
        [this](std::uint64_t seq) {
          Vote vote{seq};
          (void) m_backend.send(m_first_responder, vote);
          (void) m_backend.send(m_second_responder, vote);
        },
        [this](std::uint64_t seq) { return m_vote_done > seq; });
  }

  /** Times `ack_kernel` and `quorum_kernel` where this node offloads, and prints their two skips elsewhere. */
  void time_kernel_side_primitives() {
    if (!m_offloads) {
      std::cout
          << "PRIM-SKIP primitive=ack_kernel reason=no-offload\nPRIM-SKIP primitive=quorum_kernel reason=no-offload\n";
      return;
    }

    time_round_trip(
        "ack_kernel", 1,
        [this](std::uint64_t seq) {
          KernelPing ping{MARK, 0, seq};
          (void) m_backend.send(m_first_responder, ping);
        },
        [this](std::uint64_t seq) { return m_kernel_ping_done > seq; });

    time_round_trip(
        "quorum_kernel", 1,
        [this](std::uint64_t seq) {
          KernelVote vote{MARK, 0, seq};
          (void) m_backend.send(m_first_responder, vote);
          (void) m_backend.send(m_second_responder, vote);
        },
        [this](std::uint64_t seq) { return m_kernel_vote_done > seq; });
  }

  /** Times `read`, `write` and `cas` on a word of the first responder, on a backend with a one-sided plane, and prints
   * their three skips elsewhere. */
  void time_one_sided_verbs() {
    backends::OneSided *plane = m_backend.one_sided();
    if (plane == nullptr || !plane->supported()) {
      std::cout
          << "PRIM-SKIP primitive=read reason=no-one-sided\nPRIM-SKIP primitive=write reason=no-one-sided\nPRIM-SKIP primitive=cas reason=no-one-sided\n";
      return;
    }

    time_one_sided("read", [this, plane] { (void) plane->read_word(m_first_responder, ONE_SIDED_WORD); });
    time_one_sided("write", [this, plane] { plane->write_word(m_first_responder, ONE_SIDED_WORD, 1); });
    time_one_sided("cas", [this, plane] { (void) plane->cas_word(m_first_responder, ONE_SIDED_WORD, 1, 1); });
  }

  Commpass &m_instance;
  backends::Backend &m_backend;
  const std::string m_backend_name;
  const std::string m_power;
  const std::uint64_t m_ops;
  const net::Position m_first_responder;
  const net::Position m_second_responder;
  const bool m_offloads;  ///< Whether this node runs kernel-side routines.
  Timer m_timer;

  /** The kernel-side quorum's handle, held for the run on a node that offloads. */
  std::optional<xdp::QuorumHandle> m_kernel_quorum;

  /** One past the last sequence number answered, by payload type: a round trip is done when its number is below. */
  std::uint64_t m_ping_done{0};
  std::uint64_t m_windowed_ping_done{0};
  std::uint64_t m_ack_done{0};
  std::uint64_t m_kernel_ping_done{0};
  std::uint64_t m_vote_done{0};
  std::uint64_t m_kernel_vote_done{0};
  std::size_t m_timed{0};  ///< The primitives timed so far: the count `PRIM-DONE` prints.
};
}  // namespace

/** Parses the command line and calls `init`, then serves as a responder or runs the initiator. */
int main(int argc, char **argv) {
  examples::args::register_example_backends();
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);

  if (argc < FIRST_OPTION_ARGUMENT) {
    std::cerr << "usage: " << argv[0] << USAGE;
    return 1;
  }
  Config config;
  try {
    config = parse(argc, argv);
  } catch (const examples::args::Usage &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }

  try {
    Commpass instance =
        Commpass::init(config.iface, config.peers,
                       Commpass::Options{.backend = config.backend,
                                         .system = {.power_level = examples::args::parse_power(config.power)}});
    if (examples::args::index_of(config.peers, instance.local_system().name()) != 0) {
      serve_as_responder(instance);
      return 0;
    }
    Initiator initiator(instance, config);
    initiator.run();
    return 0;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
