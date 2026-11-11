#include "args.h"
#include "commpass.h"
#include "fatal.h"
#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/update.h"
#include "ready.h"
#include "utils/error.h"
#include "xdp/programs/subprogs/quorum.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <thread>

/*
 * quorum_kernel: a kernel-side quorum. The first peer installs an XDP routine that counts Messages with kind == 3 from
 * distinct senders. The second message completes the quorum of two. The kernel rewrites it (kind = 2, value = 100),
 * updates the state (marker = 3) and surfaces it to user space, where it is printed. The second and third peers send
 * one Message each: the third at once, the second a second later. The fourth is a bystander that exits after
 * discovery. It shows `Commpass::quorum_kernel` with a state, and the handle it returns (`tally()`). Run:
 * `quorum_kernel <interface> name=ip name=ip name=ip name=ip` (AF_XDP). The first peer prints `Discovery completed;
 * backend: afxdp` and `Received packet: 2 100`.
 */

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/** The initial `marker` of the state: another value than the one the kernel-side update installs. */
constexpr int INITIAL_MARKER = 1;

/** The initial `untouched` of the state. */
constexpr int INITIAL_UNTOUCHED = 5;

/**
 * The `marker` the kernel-side update installs at the quorum. The update renders it into its text.
 */
constexpr int EXPECTED_MARKER = 3;

// The receiver's check of the state proves the kernel-side update ran only if the state did not start at that value.
static_assert(INITIAL_MARKER != EXPECTED_MARKER, "the state must start at another marker than the update installs");

/** The `kind` the kernel-side condition matches and the senders send. The condition renders it into its text. */
constexpr int MATCHING_KIND = 3;

/** The `value` the senders send: rewritten to 100 by the kernel. */
constexpr int SENT_VALUE = 10;

/** How long the first sender (the second peer) waits after the receiver's announcement. The other sender sends at
 * once, so the quorum closes on the delayed packet. */
constexpr auto FIRST_SENDER_DELAY = 1s;

/** How long the receiver announces itself and waits for the quorum's packet. */
constexpr auto BUDGET = 10s;
}  // namespace

/** What a sender sends and the kernel rewrites at the quorum. */
struct Message {
  int kind;   ///< What the condition matches: 3 as sent, 2 once the kernel rewrote it.
  int value;  ///< 10 as sent, 100 once the kernel rewrote it.
};

/** The state shared with the kernel: the quorum's update writes `marker`. */
struct SharedState : public commpass::State {
  int marker{};     ///< Set to 3 by the kernel-side update.
  int untouched{};  ///< A second field: no routine writes it.

  SharedState() = default;

  SharedState(int initial_marker, int initial_untouched) : marker(initial_marker), untouched(initial_untouched) {}
};

/** Parses the command line and calls `init` over AF_XDP. The receiver then installs its kernel-side quorum, announces
 * itself and checks what the kernel left in the state and the tally. A sender waits for the announcement and sends one
 * Message. */
int main(int argc, char **argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    if (argc < 2) {
      throw examples::args::Usage("missing <interface>");
    }
    const auto peers = examples::args::parse_peers(examples::args::words_from(argc, argv, 2), 4);
    Commpass instance = Commpass::init(argv[1], peers, Commpass::Options{.backend = backends::Kind::AFXDP});
    // A script reads the backend from this line.
    std::cout << "Discovery completed; backend: " << backends::to_string(instance.backend_kind()) << '\n';
    const auto state = instance.create_state<SharedState>(INITIAL_MARKER, INITIAL_UNTOUCHED);
    const std::size_t my_index = examples::args::index_of(peers, instance.local_system().name());

    if (my_index == 0) {
      const xdp::QuorumHandle quorum =
          instance.quorum_kernel<Message>(2, meta::Condition("{} == {}", &Message::kind, MATCHING_KIND),
                                          {U("{} = 2", &Message::kind), U("{} = 100", &Message::value),
                                           U("{} = {}", &SharedState::marker, EXPECTED_MARKER)});

      // The packet the kernel surfaces at the quorum reaches a routine of the loop; the node steps the loop until it
      // does.
      bool got = false;
      instance.receive<Message>(std::true_type{}, [&](net::Position, Message &message) {
        std::cout << "Received packet: " << message.kind << " " << message.value << '\n';
        got = true;
      });

      // Announce to the two senders until the quorum's packet surfaces: the readiness handshake of the demos. A frame
      // sent a fixed time after init would race this node's XDP attach.
      const std::array senders{instance.cluster().position(peers[1].first),
                               instance.cluster().position(peers[2].first)};
      (void) examples::ready::announce_until(instance, senders, [&] { return got; }, BUDGET);
      if (!got) {
        std::cerr << "quorum_kernel: no packet surfaced within " << std::chrono::seconds{BUDGET}.count() << " s\n";
        return 2;
      }

      // The state started at `INITIAL_MARKER`: it reads `EXPECTED_MARKER` only if the kernel-side update wrote it.
      if (state->marker != EXPECTED_MARKER) {
        std::cerr << "quorum_kernel: the kernel-side quorum did not update the state (marker=" << state->marker
                  << ")\n";
        return 2;
      }

      // The handle reads the round the kernel kept: two distinct senders, the quorum of two.
      if (quorum.tally() != 2) {
        std::cerr << "quorum_kernel: the kernel's round holds a tally of " << static_cast<int>(quorum.tally())
                  << ", not 2\n";
        return 2;
      }
      return 0;
    }

    if (my_index == 1 || my_index == 2) {
      // Send once the receiver has announced itself. The first sender (index 1) waits a second longer, so the other
      // sender's packet arrives first and the quorum closes on the delayed one.
      if (!examples::ready::await(instance, instance.cluster().position(peers[0].first))) {
        std::cerr << "quorum_kernel: the receiver never announced itself\n";
        return 2;
      }
      if (my_index == 1) {
        std::this_thread::sleep_for(FIRST_SENDER_DELAY);
      }
      Message message = {MATCHING_KIND, SENT_VALUE};
      instance.backend().send(instance.cluster().position(peers[0].first), message);
    }
    return 0;
  } catch (const examples::args::Usage &e) {
    std::cerr
        << e.what() << "\nusage: " << argv[0]
        << " <interface> name=ip name=ip name=ip name=ip (the first peer tallies in the kernel, the next two send)\n";
    return 1;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
