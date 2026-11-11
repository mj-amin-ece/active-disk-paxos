#include "args.h"
#include "commpass.h"
#include "fatal.h"
#include "utils/error.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>

/*
 * cron: a periodic timer on a single node. A 100 ms cron prints each tick with its offset from the first tick and
 * the jitter against the ideal schedule. The last tick stops the instance and main prints the mean. It shows
 * `Commpass::cron` and the loop's `Policy::BALANCED` wait. Run: `cron [--ticks N]` (default 10), no root. It
 * prints one `tick N at +T ms (jitter J ms)` line per tick, then `N ticks, mean |jitter| M ms`.
 */

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/** The cron's period, and the schedule the jitter is measured against. */
constexpr auto PERIOD = 100ms;

/** How many ticks run without `--ticks`. */
constexpr int DEFAULT_TICKS = 10;

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE = " [--ticks N]\n";
}  // namespace

/** Parses `--ticks N`, registers the cron on a single-node instance, runs it, and prints the mean jitter. A count
 * that is not a whole number of at least one tick is a usage error. */
int main(int argc, char *const *argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);

  int ticks_wanted = DEFAULT_TICKS;
  try {
    for (int i = 1; i < argc; ++i) {
      if (std::string(argv[i]) == "--ticks" && i + 1 < argc) {
        // The tick counter is an `int`: a count above what it holds runs as many ticks as it can count.
        const std::uint64_t count = examples::args::parse_count(argv[++i], "--ticks", 1);
        ticks_wanted = static_cast<int>(std::min<std::uint64_t>(count, std::numeric_limits<int>::max()));
      } else {
        std::cerr << "usage: " << argv[0] << USAGE;
        return 1;
      }
    }
  } catch (const examples::args::Usage &error) {
    std::cerr << error.what() << "\nusage: " << argv[0] << USAGE;
    return 1;
  }

  // Written by the cron body on the loop thread (the thread inside `run()`), read by main after `run()` returned:
  // nothing to synchronise.
  int ticks = 0;
  double abs_jitter_ms = 0;
  try {
    auto instance = Commpass::init("lo");
    std::chrono::steady_clock::time_point first;
    const double period_ms = std::chrono::duration<double, std::milli>(PERIOD).count();

    instance.cron(PERIOD, async::Policy::BALANCED, [&] {
      if (ticks >= ticks_wanted) {
        return;  // the entry stays armed until the instance is gone
      }

      const auto now = std::chrono::steady_clock::now();
      if (ticks == 0) {
        first = now;
      }
      ++ticks;
      const double at_ms = std::chrono::duration<double, std::milli>(now - first).count();
      const double jitter_ms = at_ms - (static_cast<double>(ticks - 1) * period_ms);
      abs_jitter_ms += std::abs(jitter_ms);
      std::cout << "tick " << ticks << " at +" << std::fixed << std::setprecision(1) << at_ms << " ms (jitter "
                << std::showpos << jitter_ms << std::noshowpos << " ms)\n";

      if (ticks == ticks_wanted) {
        instance.stop();
      }
    });
    instance.run();
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }

  std::cout << ticks << " ticks, mean |jitter| " << std::fixed << std::setprecision(2) << (abs_jitter_ms / ticks)
            << " ms\n";
  return 0;
}
