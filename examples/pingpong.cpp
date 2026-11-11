#include "args.h"
#include "backends/backend.h"
#include "commpass.h"
#include "fatal.h"
#include "meta/payload_tag.h"
#include "system/nic/network_interface.h"
#include "utils/error.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

/*
 * pingpong: a two-party round-trip probe over the backend the library selects or `--backend` names. The first peer
 * initiates and counts round-trips, the second echoes the received frame back, any further peer runs `init` and
 * exits. It shows `Backend::send`, `receive`, `ack` and a program that steps the loop itself. Run:
 * `pingpong <interface> <iterations> [--backend udp|afxdp|rdma] [--verify] [--window N] [--pair | name=ip name=ip
 * ...]`. The initiator prints `Discovery completed; backend: K`, `Elapsed: ...` and `Avg round-trip: ...`.
 */

// --verify fills every ping with a pattern derived from its counter. It checks the echoed bytes, and that every
// counter is echoed exactly once. --window N keeps N pings in flight (default 1: one at a time). The responder sends
// the received frame itself back. Take a backend that lets the receive ring and the send ring own one frame at the
// same time (AF_XDP zero-copy). It would corrupt or duplicate echoes once several are in flight. One at a time never
// overlaps and cannot show it. Exit code 2 on a mismatch, a duplicate, or five seconds without an echo.
//
// The start is a handshake, not a sleep. The responder announces itself every 100 ms, from the moment it reaches its
// receive loop until the first ping arrives. The announcement is `Ready`, its own payload type, so the frame tag
// keeps it out of the ping path. The initiator sends its window when it hears one. A fixed one-second sleep would
// lose the whole window to a responder that finished its init later (seen with AF_XDP and a window of 64). Exit code
// 2 too when no responder announces itself within 30 s.
//
// --pair hosts both parties in this one process, as two instances over <interface>. The responder's instance runs on
// a second thread, the initiator's on this one. Each has its own port, and the peer list is the interface's own
// address twice; no peer words then. UDP or RDMA only: with AF_XDP under --pair the program says why and exits with
// 2. Otherwise the exit code and the lines are the two-host run's.

using namespace commpass;
using namespace commpass::system;
using commpass::backends::Kind;

namespace {
/** The words the pattern fills in a ping, besides its counter. */
constexpr std::size_t CHECK_WORDS = 16;

/** A ping: its counter and, under --verify, a pattern derived from it. */
struct Ping {
  std::uint64_t counter;
  std::uint64_t check[CHECK_WORDS];
};

/** The responder's "I am listening": its own type, so its frames carry their own tag. */
struct Ready {
  std::uint64_t magic;
};

/** The announcement's mark: the bytes "READY!!!". */
constexpr std::uint64_t READY_MAGIC = 0x5245414459212121ULL;

/** The period of the responder's announcements. */
constexpr auto ANNOUNCE = std::chrono::milliseconds(100);

/** How long either party waits for the other at the start. */
constexpr auto START_BUDGET = std::chrono::seconds(30);

/** A step without any event for this long ends the run: the other party is gone. */
constexpr auto ECHO_TIMEOUT = std::chrono::seconds(5);

/** The pattern's odd multiplier over the counter: the 64-bit golden ratio. */
constexpr std::uint64_t PATTERN_COUNTER_MULTIPLIER = 0x9E3779B97F4A7C15ULL;

/** The pattern's odd multiplier over the word's index. */
constexpr std::uint64_t PATTERN_WORD_MULTIPLIER = 0xD1B54A32D192ED03ULL;

/** The initiator instance's port under --pair. */
constexpr std::uint16_t PAIR_INITIATOR_PORT = 13700;

/** The responder instance's port under --pair. */
constexpr std::uint16_t PAIR_RESPONDER_PORT = 13701;

/** The initiator's name in the peer list under --pair. */
constexpr const char *PAIR_INITIATOR_NAME = "a";

/** The responder's name in the peer list under --pair. */
constexpr const char *PAIR_RESPONDER_NAME = "b";

/** The words before the options: the program, the interface, the count. */
constexpr int FIXED_WORDS = 3;

/** A round trip is two one-way legs. */
constexpr double LEGS_PER_ROUND_TRIP = 2.0;

/** Word `i` of ping `counter`'s pattern: the two products mixed by exclusive or, so every word of every ping
 * differs. */
std::uint64_t pattern(std::uint64_t counter, std::uint64_t i) {
  return ((counter + 1) * PATTERN_COUNTER_MULTIPLIER) ^ (i * PATTERN_WORD_MULTIPLIER);
}

/** Writes the counter and its pattern into `ping`. */
void fill(Ping &ping, std::uint64_t counter) {
  ping.counter = counter;
  for (std::uint64_t i = 0; i < CHECK_WORDS; ++i) {
    ping.check[i] = pattern(counter, i);
  }
}

/** The outcome of one party's run. */
struct Outcome {
  int exit_code{0};
};

/**
 * One party's run (the initiator or the responder), over an instance already initialised: the routines, the
 * handshake, the pings and echoes, the result lines. The program steps the loop itself instead of calling `run()`.
 */
class Party {
 public:
  /** The party over `instance`, with its role, the two positions and the run's shape. */
  Party(Commpass &instance, bool is_initiator, net::Position initiator_position, net::Position responder_position,
        std::uint64_t iterations, bool verify, std::uint64_t window)
      : m_instance(instance), m_backend(instance.backend()), m_is_initiator(is_initiator),
        m_initiator_position(initiator_position), m_responder_position(responder_position), m_iterations(iterations),
        m_verify(verify), m_window(window), m_seen(verify ? iterations : 0, 0) {}

  /** Registers the routines, runs the handshake and the measured run, and prints the lines, in that order. */
  Outcome run() {
    register_routines();
    if (!handshake()) {
      return Outcome{.exit_code = m_exit_code};
    }
    pump();
    report();
    return Outcome{.exit_code = m_exit_code};
  }

 private:
  /**
   * Registers the party's routines. The responder's echo is an ack routine, which sends the received frame itself
   * back. That is what exposes a backend that lets the receive ring and the send ring own one frame at once. The
   * initiator's routine verifies and counts the echo and sends the next ping. A Ready has its own type, so its frames
   * never reach the ping routine.
   */
  void register_routines() {
    if (m_is_initiator) {
      m_instance.receive<Ready>([](net::Position, const Ready &ready) { return ready.magic == READY_MAGIC; },
                                [&](net::Position, Ready &) { m_ready = true; });
      m_instance.receive<Ping>(std::true_type{}, [&](net::Position, Ping &ping) { take_echo(ping); });
    } else {
      m_instance.ack<Ping>(std::true_type{}, [&](net::Position, Ping &) {
        m_started = true;
        if (++m_echoes >= m_iterations) {
          m_done = true;  // every ping is echoed exactly once: the ack sends the frame back after this
        }
      });
    }
  }

  /** Takes an echo on the initiator: verifies it under --verify (a mismatch or a duplicate ends the run with 2), counts
   * it and sends the next ping. */
  void take_echo(const Ping &ping) {
    if (m_verify) {
      for (std::uint64_t i = 0; i < CHECK_WORDS; ++i) {
        if (ping.check[i] != pattern(ping.counter, i)) {
          std::cout << "pingpong: payload mismatch in the echo of ping " << ping.counter << " word " << i << '\n';
          fail();
          return;
        }
      }
      if (ping.counter >= m_iterations || m_seen[ping.counter] != 0) {
        std::cout << "pingpong: echo of ping " << ping.counter << " received twice\n";
        fail();
        return;
      }
      m_seen[ping.counter] = 1;
    }

    ++m_echoes;
    if (m_next_to_send < m_iterations) {
      send_next();
    }
    if (m_echoes >= m_iterations) {
      m_done = true;
    }
  }

  /** Records a failed verification: sets exit code 2 and ends the run. */
  void fail() {
    m_exit_code = 2;
    m_done = true;
  }

  /** Sends a fresh ping (counters 0, 1, 2, ...) to the responder. */
  void send_next() {
    Ping ping{};
    fill(ping, m_next_to_send++);
    m_backend.send(m_responder_position, ping);
  }

  /**
   * Runs the start. The initiator waits for the responder's announcement, then sends its window. The responder
   * announces itself until the first ping arrives, which is echoed like the rest.
   * \return whether the run may start (false: the lines say why, the exit code is set)
   */
  bool handshake() {
    const auto give_up = std::chrono::steady_clock::now() + START_BUDGET;

    // The initiator waits for the announcement, then sends its window.
    if (m_is_initiator) {
      while (!m_ready && std::chrono::steady_clock::now() < give_up) {
        (void) m_instance.step(ANNOUNCE);
      }
      if (!m_ready) {
        std::cout << "pingpong: the responder never announced itself within " << START_BUDGET.count() << " s\n";
        m_exit_code = 2;
        return false;
      }
      for (std::uint64_t in_flight = 0; in_flight < m_window && m_next_to_send < m_iterations; ++in_flight) {
        send_next();
      }
      return true;
    }

    // The responder announces itself until the first ping arrives.
    while (!m_started && std::chrono::steady_clock::now() < give_up) {
      Ready announce{READY_MAGIC};
      m_backend.send(m_initiator_position, announce);
      (void) m_instance.step(ANNOUNCE);
    }
    if (!m_started) {
      std::cout << "pingpong: no ping within " << START_BUDGET.count() << " s; the initiator is gone\n";
      m_exit_code = 0;
      return false;
    }
    return true;
  }

  /**
   * Runs the measured part: one iteration of the loop per event. An echo (the initiator) or a ping (the responder)
   * makes `step` return true the moment its routine ran. ECHO_TIMEOUT without any event ends the run; a late Ready
   * would count as an event, harmlessly. Nothing else is measured per echo: no clock read, no bookkeeping.
   */
  void pump() {
    m_start = std::chrono::high_resolution_clock::now();
    while (!m_done) {
      if (!m_instance.step(ECHO_TIMEOUT)) {
        if (m_is_initiator) {
          std::cout << "pingpong: no echo for " << ECHO_TIMEOUT.count() << " s after " << m_echoes << " of "
                    << m_iterations << " round-trips\n";
          m_exit_code = 2;
        }
        break;  // the responder: no ping for the timeout, the initiator is gone
      }
    }
    m_end = std::chrono::high_resolution_clock::now();
  }

  /**
   * Prints the lines. First the conditions the backend met and survived, only when there is something to say: the
   * program steps the loop itself, so the line `run()` prints never appears. Then, on a clean initiator, the round-trip
   * figures.
   */
  void report() const {
    if (const auto &stats = m_backend.stats();
        stats.tx_wakeups_refused != 0 || stats.send_drops != 0 || stats.send_errors != 0 || stats.receive_errors != 0) {
      std::cout << "pingpong: backend met " << stats.tx_wakeups_refused << " refused TX wake-up(s) (retried), "
                << stats.send_drops << " send(s) dropped, " << stats.send_errors << " send error(s), "
                << stats.receive_errors << " receive error(s)\n";
    }

    if (m_is_initiator && m_exit_code == 0) {
      const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(m_end - m_start).count();
      const double rtt_us = static_cast<double>(elapsed_us) / static_cast<double>(m_iterations);
      std::cout << "Elapsed: " << elapsed_us << " us over " << m_iterations << " round-trips, window " << m_window
                << (m_verify ? ", every echo verified" : "") << "\n";
      std::cout << "Avg round-trip: " << rtt_us << " us (one-way ~" << (rtt_us / LEGS_PER_ROUND_TRIP) << " us)\n";
    }
  }

  Commpass &m_instance;
  backends::Backend &m_backend;
  const bool m_is_initiator;
  const net::Position m_initiator_position;
  const net::Position m_responder_position;
  const std::uint64_t m_iterations;
  const bool m_verify;
  const std::uint64_t m_window;
  // The initiator sends fresh pings (counters 0, 1, 2, ...) and keeps `window` of them in flight; the responder
  // echoes the received packet in place.
  std::uint64_t m_next_to_send{0};
  std::uint64_t m_echoes{0};
  std::vector<std::uint8_t> m_seen;  ///< under --verify, 1 for every counter whose echo arrived
  int m_exit_code{0};
  bool m_done{false};
  bool m_ready{false};    ///< the initiator: the responder announced itself
  bool m_started{false};  ///< the responder: the first ping arrived
  std::chrono::high_resolution_clock::time_point m_start;
  std::chrono::high_resolution_clock::time_point m_end;
};

/** Runs one party over `instance`: the initiator when `my_name` is `initiator`, the responder otherwise. */
Outcome run_party(Commpass &instance, const std::string &my_name, const std::string &initiator,
                  const std::string &responder, std::uint64_t iterations, bool verify, std::uint64_t window) {
  Party party(instance, my_name == initiator, instance.cluster().position(initiator),
              instance.cluster().position(responder), iterations, verify, window);
  return party.run();
}

/** The command line after the interface: the count, the options and the peer words. */
struct Arguments {
  std::uint64_t iterations{0};
  std::optional<Kind> backend;
  bool verify{false};
  bool pair{false};
  std::uint64_t window{1};
  std::vector<char *> peer_words;
};

/** Parses the command line from `argv[2]` on: the count, then the options and the peer words. Throws
 * `examples::args::Usage` on a bad count, window or backend word. */
Arguments parse_arguments(int argc, char *const *argv) {
  Arguments arguments;
  arguments.iterations = examples::args::parse_count(argv[2], "iterations", 1);
  for (int i = FIXED_WORDS; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--verify") {
      arguments.verify = true;
    } else if (argument == "--pair") {
      arguments.pair = true;
    } else if (argument == "--window") {
      if (i + 1 >= argc) {
        throw examples::args::Usage("--window needs a positive count");
      }
      arguments.window = examples::args::parse_count(argv[i + 1], "--window", 1);
      ++i;
    } else if (argument == "--backend") {
      if (i + 1 >= argc) {
        throw examples::args::Usage("--backend needs " + examples::args::backend_words());
      }
      arguments.backend = examples::args::parse_backend(argv[++i]);
    } else {
      arguments.peer_words.push_back(argv[i]);
    }
  }
  return arguments;
}

/**
 * Runs both parties in this process: the responder's instance on a second thread, the initiator's on this one. Their
 * inits overlap, as discovery needs.
 * \return the exit code: the initiator's unless it is 0, then the responder's
 */
int run_pair(const char *interface, const Arguments &arguments) {
  if (arguments.backend == Kind::AFXDP) {
    std::cerr << "--pair: two AF_XDP instances in one process would share the queue set; use --backend udp or rdma\n";
    return 2;
  }
  if (!arguments.peer_words.empty()) {
    std::cerr << "--pair takes no peer words: the two parties are this process's two instances\n";
    return 1;
  }

  // The peer list: the interface's own address twice, one port each.
  const std::string address = NetworkInterface(std::string(interface)).default_ip().to_string();
  const Commpass::RemoteNodesList pair_peers{
      {PAIR_INITIATOR_NAME, address + ":" + std::to_string(PAIR_INITIATOR_PORT)},
      {PAIR_RESPONDER_NAME, address + ":" + std::to_string(PAIR_RESPONDER_PORT)}};

  // The responder, on a thread of its own.
  Outcome responder_outcome{.exit_code = 2};
  std::atomic<Commpass *> responder_instance{nullptr};  // the initiator stops it once its run is over
  std::thread responder([&] {
    try {
      Commpass responder_commpass = Commpass::init(
          interface, pair_peers, Commpass::Options{.backend = arguments.backend, .port = PAIR_RESPONDER_PORT});
      responder_instance.store(&responder_commpass);
      responder_outcome = run_party(responder_commpass, PAIR_RESPONDER_NAME, PAIR_INITIATOR_NAME, PAIR_RESPONDER_NAME,
                                    arguments.iterations, arguments.verify, arguments.window);
      responder_instance.store(nullptr);
    } catch (const std::exception &e) {
      // An init that fails (the port in use): the exit code says so, the thread never terminates the process.
      std::cerr << "pingpong: the responder failed: " << e.what() << '\n';
    }
  });

  // The initiator, on this thread.
  Outcome initiator_outcome{.exit_code = 2};
  try {
    Commpass initiator_commpass = Commpass::init(
        interface, pair_peers, Commpass::Options{.backend = arguments.backend, .port = PAIR_INITIATOR_PORT});
    std::cout << "Discovery completed; backend: " << backends::to_string(initiator_commpass.backend_kind())
              << " (two instances in one process)\n";
    initiator_outcome = run_party(initiator_commpass, PAIR_INITIATOR_NAME, PAIR_INITIATOR_NAME, PAIR_RESPONDER_NAME,
                                  arguments.iterations, arguments.verify, arguments.window);
  } catch (const std::exception &e) {
    std::cerr << "pingpong: the initiator failed: " << e.what() << '\n';
  }

  if (Commpass *responder_commpass = responder_instance.load(); responder_commpass != nullptr) {
    responder_commpass->stop();  // every echo is in: the responder need not wait its timeout for a ping
  }
  responder.join();  // on every path: a joinable thread's destructor would terminate the process
  return initiator_outcome.exit_code != 0 ? initiator_outcome.exit_code : responder_outcome.exit_code;
}

}  // namespace

/** Parses the command line, then runs the pair in one process or one party of the two-host run. For the latter it
 * calls `init`, takes the role from the peer list and runs the party. */
int main(int argc, char **argv) {               // NOLINT(misc-const-correctness): the signature the language gives main
  examples::args::register_example_backends();  // the example backends, before the first init
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);

  if (argc < FIXED_WORDS) {
    std::cerr << "usage: " << argv[0] << " <interface> <iterations> [--backend " << examples::args::backend_words()
              << "] [--verify] [--window N] [--pair | name=ip name=ip [name=ip ...]]\n";
    return 1;
  }
  Arguments arguments;
  try {
    arguments = parse_arguments(argc, argv);
  } catch (const examples::args::Usage &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }

  try {
    if (arguments.pair) {
      return run_pair(argv[1], arguments);
    }

    Commpass::RemoteNodesList peers;
    try {
      peers = examples::args::parse_peers(arguments.peer_words, 2);
    } catch (const examples::args::Usage &e) {
      std::cerr << e.what() << " (ping-pong needs at least two peers)\n";
      return 1;
    }

    Commpass instance = Commpass::init(argv[1], peers, Commpass::Options{.backend = arguments.backend});
    const std::string my_name = instance.local_system().name();
    const std::string &initiator = peers[0].first;
    const std::string &responder = peers[1].first;

    std::cout << "Discovery completed; backend: " << backends::to_string(instance.backend_kind()) << '\n';

    if (my_name != initiator && my_name != responder) {
      std::cout << my_name << ": bystander (ping-pong runs " << initiator << " <-> " << responder << "); exiting.\n";
      return 0;
    }
    return run_party(instance, my_name, initiator, responder, arguments.iterations, arguments.verify, arguments.window)
        .exit_code;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
