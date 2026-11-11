#include "args.h"
#include "backends/remote_memory.h"
#include "commpass.h"
#include "fatal.h"
#include "utils/error.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>

/*
 * passive: one-sided writes. The first peer writes a counter into the second peer's passive buffer every 100 ms,
 * <iterations> times; the second polls its buffer and prints every change, then both exit. It shows
 * `RemoteMemory::write` and `RemoteMemory::buffer` on the RDMA backend, which the library picks when both peers have a
 * device. Run: `passive <interface> <iterations> name=ip name=ip` (the first peer writes). Both print
 * `Discovery completed; backend: rdma`; the second prints `Received: N` per change.
 */

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/** The words before the peer list: the program, the interface, the count. */
constexpr int FIXED_WORDS = 3;

/** The writer's period. */
constexpr auto WRITE_EVERY = 100ms;

/** The reader's poll period: a poll, not a spin. */
constexpr auto POLL_EVERY = 1ms;

/** What the reader allows beyond the writes' own duration before it gives up. */
constexpr auto GRACE = 30s;
}  // namespace

/** Parses the command line and calls `init`, then runs the writer's loop or polls the reader's buffer. */
int main(int argc, char **argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    if (argc < FIXED_WORDS) {
      throw examples::args::Usage("missing <interface> <iterations>");
    }
    const std::uint64_t iterations = examples::args::parse_count(argv[2], "iterations");
    const auto peers = examples::args::parse_peers(examples::args::words_from(argc, argv, FIXED_WORDS), 2);
    Commpass instance = Commpass::init(argv[1], peers);
    // A script reads the backend from this line.
    std::cout << "Discovery completed; backend: " << backends::to_string(instance.backend_kind()) << '\n';
    const std::size_t my_index = examples::args::index_of(peers, instance.local_system().name());

    if (my_index == 0) {
      for (std::uint64_t counter = 1; counter <= iterations; ++counter) {
        instance.remote_memory().write(instance.cluster().position(peers[1].first), 0, counter);
        std::this_thread::sleep_for(WRITE_EVERY);
      }
      return 0;
    }

    // The NIC writes the word behind the compiler's back: a one-sided RDMA write lands by DMA. So the word is read
    // atomically, not through a plain reference the optimizer may hoist out of the loop.
    const std::atomic_ref<std::uint64_t> word(instance.remote_memory().buffer(0).get<std::uint64_t>());
    std::uint64_t seen = 0;
    const auto deadline = std::chrono::steady_clock::now() + GRACE + iterations * WRITE_EVERY;

    while (seen < iterations) {
      if (const std::uint64_t now = word.load(std::memory_order_acquire); now != seen) {
        seen = now;
        std::cout << "Received: " << seen << '\n';
      }
      if (std::chrono::steady_clock::now() > deadline) {
        std::cerr << "passive: the counter stopped at " << seen << " of " << iterations << '\n';
        return 2;
      }
      std::this_thread::sleep_for(POLL_EVERY);
    }
    return 0;
  } catch (const examples::args::Usage &e) {
    std::cerr << e.what() << "\nusage: " << argv[0]
              << " <interface> <iterations> name=ip name=ip (the first peer writes into the second's buffer)\n";
    return 1;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
