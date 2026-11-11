#include "args.h"
#include "backends/one_sided.h"
#include "commpass.h"
#include "fatal.h"
#include "utils/error.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

/*
 * atomic: a two-node smoke test of the one-sided atomic surface. The first peer idles as the passive target (its
 * CPU never touches the word). The second CASes, reads and writes the target's word 0 through the blocking verbs. It
 * then exercises the posted surface the one-sided register plane is built on, then four reads in flight. It shows
 * `OneSided::cas_word`/`OneSided::read_word`/`OneSided::write_word` and `backends::OneSided`. Run: `atomic <interface>
 * name=ip name=ip` (RDMA; the role is the position). The initiator prints the `ATOMIC-SMOKE`, `ATOMIC-BATCH` and
 * `ATOMIC-INFLIGHT` lines.
 */

// The posted surface (the second phase). A loopback CAS and READ go against the initiator's own word (the self queue
// pair). A posted read of the target and a posted WRITE of both (remote and loopback) follow. The backend's one drain
// reports them all through the plane's completion handler. Every post returns the landing slot its operation
// owns, and the completion handler reports that same slot back. The slot is opaque otherwise: it comes out of the
// target's landing ring, so it is per operation and cannot be recomputed from the target.
//
// The third phase: four reads in flight to one target at once. That is the landing ring's depth per target, which
// the depth of the RC pairs allows. At a depth of one the NIC serialises them, and some devices fail the fourth.

namespace {
using commpass::backends::OneSided;

/** How long the passive target idles before it exits. */
constexpr auto TARGET_IDLE = std::chrono::seconds(30);

/** What the initiator gives the target to finish its own init before hitting its word. */
constexpr auto TARGET_SETTLE = std::chrono::seconds(2);

/** One step of the loop while awaiting a completion. */
constexpr auto STEP = std::chrono::milliseconds(1);

// The blocking phase's values.
constexpr std::uint64_t CAS_VALUE = 42;     ///< what the CAS installs over 0
constexpr std::uint64_t WRITTEN_VALUE = 7;  ///< what the write then stores

// The posted phase's words and values.
constexpr std::size_t SELF_WORD = 1;             ///< this node's own word, for the loopback CAS and read
constexpr std::uint64_t SELF_CAS_VALUE = 99;     ///< what the loopback CAS installs over 0
constexpr std::size_t UNTOUCHED_WORD = 9;        ///< never written by anyone: must still read 0
constexpr std::size_t WRITE_WORD = 5;            ///< the target's word the posted write stores into
constexpr std::uint64_t WRITE_VALUE = 0xABCDEF;  ///< what both posted writes store
constexpr std::size_t SELF_WRITE_WORD = 2;       ///< this node's own word, for the loopback write

// The third phase.
constexpr std::size_t IN_FLIGHT = 4;                       ///< reads in flight to one target at once
constexpr auto INFLIGHT_BUDGET = std::chrono::seconds(5);  ///< how long their completions may take

/**
 * Runs the first phase, over the blocking verbs. It CASes word 0 from 0 to CAS_VALUE (expect the pre-swap 0), reads
 * it (expect CAS_VALUE), writes WRITTEN_VALUE and reads again (expect it). It then prints the ATOMIC-SMOKE line.
 */
bool blocking_phase(OneSided &plane, commpass::net::Position target) {
  const std::uint64_t before = plane.cas_word(target, 0, 0, CAS_VALUE);
  const std::uint64_t after = plane.read_word(target, 0);
  plane.write_word(target, 0, WRITTEN_VALUE);
  const std::uint64_t final_value = plane.read_word(target, 0);
  const bool blocking_ok = before == 0 && after == CAS_VALUE && final_value == WRITTEN_VALUE;
  std::printf("ATOMIC-SMOKE before=%llu after=%llu final=%llu ok=%d\n", static_cast<unsigned long long>(before),
              static_cast<unsigned long long>(after), static_cast<unsigned long long>(final_value),
              static_cast<int>(blocking_ok));
  return blocking_ok;
}

/**
 * Runs the second phase, over the posted surface, then prints the ATOMIC-BATCH line. Its steps:
 * - a loopback CAS and read of this node's own word;
 * - two remote reads: word 0 holds WRITTEN_VALUE, UNTOUCHED_WORD must still read 0. A read that returned a stale
 *   landing value or addressed the wrong word cannot satisfy both;
 * - a posted write of a remote word, read back with its neighbour: a write that spilled one word over would show there;
 * - the same write over the loopback pair.
 */
bool batch_phase(commpass::Commpass &instance, OneSided &plane, commpass::net::Position target) {
  bool batch_ok = true;
  // Step the instance's loop until the slot we posted comes back. The loop's poll runs the backend's one drain,
  // which runs the handler, and a reported completion ends the step.
  std::optional<std::uint16_t> awaited;
  bool seen = false;
  plane.set_completion_handler([&](const OneSided::Completion &completion) {
    if (!awaited.has_value() || completion.slot != *awaited) {
      return;  // another operation's completion; not what this step awaits
    }
    seen = true;
    batch_ok = batch_ok && completion.ok;
  });
  const auto reap = [&](std::uint16_t slot) {
    awaited = slot;
    seen = false;
    while (!seen) {
      (void) instance.step(STEP);
    }
    awaited.reset();
  };

  const commpass::net::Position self = instance.cluster().self();
  std::uint16_t slot = plane.post_cas(self, SELF_WORD, 0, SELF_CAS_VALUE);
  reap(slot);
  const std::uint64_t self_before = plane.landing_word(slot);
  slot = plane.post_read(self, SELF_WORD);
  reap(slot);
  const std::uint64_t self_after = plane.landing_word(slot);

  slot = plane.post_read(target, 0);
  reap(slot);
  const std::uint64_t remote_word = plane.landing_word(slot);
  slot = plane.post_read(target, UNTOUCHED_WORD);
  reap(slot);
  const std::uint64_t remote_untouched = plane.landing_word(slot);

  // The posted WRITE lands no value in its landing word: it only completes, and the word holds the source this node
  // staged. So the value is read back explicitly, with its neighbour.
  slot = plane.post_write(target, WRITE_WORD, WRITE_VALUE);
  reap(slot);
  const std::uint64_t write_neighbour = plane.read_word(target, WRITE_WORD + 1);  // expect 0
  const std::uint64_t written = plane.read_word(target, WRITE_WORD);              // expect WRITE_VALUE

  // Same verb over the loopback pair, against one of this node's own words: the path a one-sided quorum protocol
  // takes to its local replica. It is read back the same way, through the posted surface (`OneSided::read_word` only
  // addresses peers). Each read-back lands in its own slot, so the staged source of the write above cannot be mistaken
  // for a fetched value.
  slot = plane.post_write(self, SELF_WRITE_WORD, WRITE_VALUE);
  reap(slot);
  slot = plane.post_read(self, SELF_WORD);  // expect the SELF_CAS_VALUE the CAS above left
  reap(slot);
  const std::uint64_t self_reread = plane.landing_word(slot);
  slot = plane.post_read(self, SELF_WRITE_WORD);
  reap(slot);
  const std::uint64_t self_written = plane.landing_word(slot);

  batch_ok = batch_ok && self_before == 0 && self_after == SELF_CAS_VALUE && remote_word == WRITTEN_VALUE
      && remote_untouched == 0 && write_neighbour == 0 && written == WRITE_VALUE && self_reread == SELF_CAS_VALUE
      && self_written == WRITE_VALUE;
  std::printf("ATOMIC-BATCH self_before=%llu self_after=%llu remote_word0=%llu remote_word%zu=%llu "
              "written=%llu neighbour=%llu self_written=%llu ok=%d\n",
              static_cast<unsigned long long>(self_before), static_cast<unsigned long long>(self_after),
              static_cast<unsigned long long>(remote_word), UNTOUCHED_WORD,
              static_cast<unsigned long long>(remote_untouched), static_cast<unsigned long long>(written),
              static_cast<unsigned long long>(write_neighbour), static_cast<unsigned long long>(self_written),
              static_cast<int>(batch_ok));
  plane.set_completion_handler([](const OneSided::Completion &) {});  // the handler above captured this phase's locals
  return batch_ok;
}

/**
 * Runs the third phase: posts IN_FLIGHT reads of the target's word 0 at once. Every completion must arrive and every
 * landing word must hold WRITTEN_VALUE. The depth is the capability's (`landing-ring-exhausted` names it); the
 * example includes no backend. It then prints the ATOMIC-INFLIGHT line.
 */
bool inflight_phase(commpass::Commpass &instance, OneSided &plane, commpass::net::Position target,
                    const std::string &target_name) {
  std::map<std::uint16_t, bool> inflight;  // slot -> ok, as the completions arrive
  plane.set_completion_handler(
      [&](const OneSided::Completion &completion) { inflight[completion.slot] = completion.ok; });

  std::vector<std::uint16_t> posted;
  posted.reserve(IN_FLIGHT);
  for (std::size_t i = 0; i < IN_FLIGHT; ++i) {
    posted.push_back(plane.post_read(target, 0));
  }
  const auto give_up = std::chrono::steady_clock::now() + INFLIGHT_BUDGET;
  while (inflight.size() < posted.size() && std::chrono::steady_clock::now() < give_up) {
    (void) instance.step(STEP);
  }

  bool inflight_ok = inflight.size() == posted.size();
  for (const std::uint16_t slot : posted) {
    const auto it = inflight.find(slot);
    inflight_ok = inflight_ok && it != inflight.end() && it->second && plane.landing_word(slot) == WRITTEN_VALUE;
  }
  std::printf("ATOMIC-INFLIGHT target=%s posted=%zu completed=%zu ok=%d\n", target_name.c_str(), posted.size(),
              inflight.size(), static_cast<int>(inflight_ok));
  return inflight_ok;
}
}  // namespace

/** Parses the command line, calls `init` over RDMA and checks the capability. The target then idles, and the initiator
 * runs its three phases. */
int main(int argc, char **argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  commpass::Commpass::RemoteNodesList peers;
  try {
    if (argc < 2) {
      throw examples::args::Usage("missing <interface>");
    }
    peers = examples::args::parse_peers(examples::args::words_from(argc, argv, 2), 2);
  } catch (const examples::args::Usage &e) {
    std::cerr << e.what() << "\nusage: " << argv[0]
              << " <interface> name=ip name=ip (the first peer is the target, the second the initiator)\n";
    return 1;
  }

  try {
    auto instance = commpass::Commpass::init(argv[1], peers, {.backend = commpass::backends::Kind::RDMA});
    auto &backend = instance.backend();

    // A script reads the selected backend from this line (the library's own INFO line is below the release build's
    // default log level).
    std::printf("Discovery completed; backend: %s\n", commpass::backends::to_string(instance.backend_kind()).c_str());

    // The capability gate comes first, on both roles. Every call below throws on a device whose atomic_cap probe came
    // back NONE. The gate ends such a run with a line that says so, where the throw would end it with the `fatal:`
    // line.
    OneSided *plane = backend.one_sided();  // the capability, not a cast
    if (plane == nullptr || !plane->supported()) {
      std::printf("ATOMIC-SMOKE unsupported (backend=%s, one-sided atomics unavailable on this device)\n",
                  commpass::backends::to_string(instance.backend_kind()).c_str());
      return 1;
    }

    if (instance.local_system().name() == peers[0].first) {  // passive target
      std::printf("ATOMIC-SMOKE target idling (atomic_words=%zu)\n", plane->words());
      std::this_thread::sleep_for(TARGET_IDLE);
      return 0;
    }

    std::this_thread::sleep_for(TARGET_SETTLE);
    const commpass::net::Position target = instance.cluster().position(peers[0].first);
    const bool blocking_ok = blocking_phase(*plane, target);
    const bool batch_ok = batch_phase(instance, *plane, target);
    const bool inflight_ok = inflight_phase(instance, *plane, target, peers[0].first);
    return blocking_ok && batch_ok && inflight_ok ? 0 : 1;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
