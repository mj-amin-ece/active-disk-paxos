#include "args.h"
#include "fatal.h"
#include "runtime/loop.h"
#include "utils/error.h"
#include "utils/policy.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <string>
#include <string_view>

/*
 * policies: the wait policies' timing error. For six intervals and the three policies, a cron runs for
 * `--per-run-ms` on a loop of its own. The mean overshoot of its period is printed as one table row. The program
 * exits when the table is complete. It shows what `Policy::HIGH_THROUGHPUT`, `BALANCED` and `LOW_POWER` cost in
 * precision on this machine. Run: `policies [--per-run-ms N]` (default 2000: six intervals x three policies = 36 s),
 * no root. It prints the header `duration policy mean_error_ns rel_error_pct` and eighteen rows.
 */

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/** How long each (interval, policy) pair runs without `--per-run-ms`. */
constexpr auto DEFAULT_PER_RUN = 2000ms;

/** A share as a percentage. */
constexpr double PERCENT = 100.0;

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE = " [--per-run-ms N]\n";

/** One row's numbers: the mean overshoot of the late ticks, and the same as a share of the interval. */
struct Measure {
  long long mean_error_ns;
  double relative_error_percent;
};

/**
 * Takes one measurement. It runs a `runtime::Loop` of its own with a cron at `interval` under `policy` and a timeout
 * that stops it after `run_for`. The overshoot of every late period is summed, then averaged over the late ticks.
 */
Measure evaluate(async::Policy policy, async::Duration interval, std::chrono::milliseconds run_for) {
  auto last_start = std::chrono::steady_clock::now();
  std::chrono::nanoseconds overshoot = 0ns;
  long long late_ticks = 0;
  runtime::Loop loop{nullptr};

  (void) loop.cron(interval, policy, [&] {
    const auto now = std::chrono::steady_clock::now();
    const auto period = std::chrono::duration_cast<std::chrono::nanoseconds>(now - last_start);
    if (period > interval) {
      overshoot += period - interval;
      ++late_ticks;
    }
    last_start = now;
  });
  (void) loop.timeout(run_for, async::Policy::LOW_POWER, [&] { loop.stop(); });
  loop.run();

  const long long mean = late_ticks == 0 ? 0 : (overshoot / late_ticks).count();
  return {mean,
          late_ticks == 0 ? 0.0
                          : (static_cast<double>(mean) * PERCENT)
                  / static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count())};
}
}  // namespace

/** Parses the command line (`--per-run-ms N`), then takes the eighteen measurements and prints each as a table row. A
 * count that is not a whole number is a usage error. */
int main(int argc, char *const *argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);

  std::chrono::milliseconds per_run = DEFAULT_PER_RUN;
  try {
    for (int i = 1; i < argc; ++i) {
      if (std::string(argv[i]) == "--per-run-ms" && i + 1 < argc) {
        per_run = std::chrono::milliseconds(examples::args::parse_count(argv[++i], "--per-run-ms"));
      } else {
        std::cerr << "usage: " << argv[0] << USAGE;
        return 1;
      }
    }
  } catch (const examples::args::Usage &error) {
    std::cerr << error.what() << "\nusage: " << argv[0] << USAGE;
    return 1;
  }

  constexpr std::array<async::Duration, 6> durations{10us, 100us, 1ms, 10ms, 100ms, 1s};
  constexpr std::array<const char *, 6> duration_names{"10us", "100us", "1ms", "10ms", "100ms", "1s"};
  constexpr std::array<async::Policy, 3> policies{async::Policy::HIGH_THROUGHPUT, async::Policy::BALANCED,
                                                  async::Policy::LOW_POWER};
  constexpr std::array<const char *, 3> policy_names{"HIGH_THROUGHPUT", "BALANCED", "LOW_POWER"};

  std::cout << "duration policy mean_error_ns rel_error_pct\n";
  try {
    for (std::size_t duration_index = 0; duration_index < durations.size(); ++duration_index) {
      for (std::size_t policy_index = 0; policy_index < policies.size(); ++policy_index) {
        const Measure measure = evaluate(policies[policy_index], durations[duration_index], per_run);
        std::cout << duration_names[duration_index] << ' ' << policy_names[policy_index] << ' ' << measure.mean_error_ns
                  << ' ' << measure.relative_error_percent << '\n';
      }
    }
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
  return 0;
}
