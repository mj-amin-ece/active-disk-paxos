#include "args.h"
#include "commpass.h"
#include "fatal.h"
#include "runtime/async/thread.h"
#include "utils/error.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <iostream>
#include <string>

/*
 * cpu: the isolation path on a single node. With `--isolation balanced|high`, `run()` isolates one core (the
 * commpass cgroup, root needed) and pins the loop's thread to it. The demo prints the cores the cron body and the
 * main thread landed on, stops after five ticks and exits, which restores the cgroups. It shows
 * `Options::system` and `async::this_thread::get_cores`. Run: `cpu [--isolation none|balanced|high] [--power
 * auto|high|balanced|low] [--cores a,b-c] [--queues n] [--interface if]` (default none). It prints `cron on cores C`,
 * `main thread on cores C` and `exiting`.
 */

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/** The cron's period. */
constexpr auto PERIOD = 100ms;

/** The tick that stops the instance. */
constexpr int TICKS = 5;
}  // namespace

/** Parses the command line (the isolation, power, cores, queues and interface words), registers the cron on an
 * isolated instance, runs it, and prints the cores each thread landed on. */
int main(int argc, char *const *argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    system::SystemConfiguration configuration;
    std::string interface = "lo";  // --interface names a NIC whose queue the configuration steers
    for (int i = 1; i < argc; ++i) {
      if (std::string(argv[i]) == "--isolation" && i + 1 < argc) {
        configuration.isolation_level = examples::args::parse_isolation(argv[++i]);
      } else if (std::string(argv[i]) == "--power" && i + 1 < argc) {
        configuration.power_level = examples::args::parse_power(argv[++i]);
      } else if (std::string(argv[i]) == "--cores" && i + 1 < argc) {
        configuration.cores = examples::args::parse_list(argv[++i], "cores");
      } else if (std::string(argv[i]) == "--queues" && i + 1 < argc) {
        configuration.queues = examples::args::parse_list(argv[++i], "queues");
      } else if (std::string(argv[i]) == "--interface" && i + 1 < argc) {
        interface = argv[++i];
      } else {
        throw examples::args::Usage(std::string("unknown word: ") + argv[i]);
      }
    }

    int ticks = 0;  // the cron body runs on the loop thread: no atomic
    {
      auto instance = Commpass::init(interface, {}, Commpass::Options{.system = configuration});
      instance.cron(PERIOD, async::Policy::BALANCED, [&] {
        const int tick = ++ticks;
        if (tick == 1) {
          // The loop's core: a cron runs on it.
          fmt::print("cron on cores {}\n", fmt::join(async::this_thread::get_cores(), ","));
        }
        if (tick == TICKS) {
          instance.stop();
        }
      });
      instance.run();
      fmt::print("main thread on cores {}\n", fmt::join(async::this_thread::get_cores(), ","));
    }

    std::cout << "exiting\n";
    return 0;
  } catch (const examples::args::Usage &e) {
    std::cerr
        << e.what() << "\nusage: " << argv[0]
        << " [--isolation none|balanced|high] [--power auto|high|balanced|low] [--cores a,b-c] [--queues n] [--interface if]\n";
    return 1;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
