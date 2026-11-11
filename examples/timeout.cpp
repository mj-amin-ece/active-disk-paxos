#include "commpass.h"
#include "fatal.h"
#include "utils/error.h"

#include <chrono>
#include <cstdio>
#include <iostream>

/*
 * timeout: a one-shot timer and its handle, on a single node. A 1 s timeout is registered. A 300 ms cron resets it
 * on its first two ticks, then leaves it alone. A cron first fires one interval after its registration, so the resets
 * come at about 300 and 600 ms. The timeout therefore fires about 1.6 s after the start and stops the instance. It
 * shows `Commpass::timeout` and `TimerHandle::reset`. Run: `timeout` (no arguments, no root). It prints `reset at +T
 * ms` twice, then `fired after T ms` and `exiting`.
 */

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/** The timeout's duration. */
constexpr auto DEADLINE = 1s;

/** The cron's period: the first two ticks reset the timeout. */
constexpr auto RESET_EVERY = 300ms;

/** How many ticks reset it before leaving it alone. */
constexpr int RESETS = 2;
}  // namespace

/** Registers the timeout and the cron on a single-node instance, runs it, and prints the exit line. */
int main(int /*argc*/, char ** /*argv*/) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  int resets = 0;  // every body runs on the loop thread: no atomic
  try {
    auto instance = Commpass::init("lo");
    const auto start = std::chrono::steady_clock::now();
    const auto ms_since_start = [start] {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    };

    async::TimerHandle deadline = instance.timeout(DEADLINE, async::Policy::LOW_POWER, [&] {
      std::cout << "fired after " << ms_since_start() << " ms\n";
      instance.stop();
    });
    instance.cron(RESET_EVERY, async::Policy::BALANCED, [&] {
      if (resets >= RESETS) {
        return;
      }
      ++resets;
      deadline.reset();
      std::cout << "reset at +" << ms_since_start() << " ms\n";
    });
    instance.run();
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
  std::cout << "exiting\n";
  return 0;
}
