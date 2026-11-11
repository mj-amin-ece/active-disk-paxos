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
 * ack_kernel: a kernel-side acknowledgement. The first peer installs an XDP routine that answers any Message with
 * kind == 3 without waking user space. The routine rewrites the Message (kind = 2, value = 100) and updates its state
 * (marker = 3). The second peer sends one such Message and prints the acknowledgement it gets back. It shows
 * `Commpass::ack_kernel`, the DSL and `create_state`. Run: `ack_kernel <interface> name=ip name=ip` (the first peer
 * acknowledges; AF_XDP). The sender prints `Received packet: 2 100`.
 */

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/**
 * The `kind` the kernel-side condition matches and the sender sends. The condition renders it into its text.
 */
constexpr int MATCHING_KIND = 3;

/** The `value` the sender sends: rewritten to 100 by the kernel. */
constexpr int SENT_VALUE = 10;

/** How long the acknowledging peer keeps announcing itself, and how long the sender waits for the answer. */
constexpr auto BUDGET = 5s;
}  // namespace

/** What the sender sends and the kernel rewrites into the acknowledgement. */
struct Message {
  int kind;   ///< What the condition matches: 3 as sent, 2 in the acknowledgement.
  int value;  ///< 10 as sent, 100 in the acknowledgement.
};

/** The state shared with the kernel: the acknowledgement's update writes `marker`. */
struct SharedState : public commpass::State {
  int marker{};     ///< Set to 3 by the kernel-side update.
  int untouched{};  ///< A second field: no routine writes it.

  SharedState() = default;
};

/** Parses the command line and calls `init` over AF_XDP. The acknowledging peer then installs its kernel-side routine
 * and announces itself. The sender waits for the announcement, sends one Message and prints the acknowledgement. */
int main(int argc, char **argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    if (argc < 2) {
      throw examples::args::Usage("missing <interface>");
    }
    const auto peers = examples::args::parse_peers(examples::args::words_from(argc, argv, 2), 2);
    Commpass instance = Commpass::init(
        argv[1], peers, Commpass::Options{.backend = backends::Kind::AFXDP, .log_level = LogLevel::INFO});
    [[maybe_unused]] const auto state = instance.create_state<SharedState>();
    const std::size_t my_index = examples::args::index_of(peers, instance.local_system().name());

    if (my_index == 0) {
      instance.ack_kernel<Message>(
          meta::Condition("{} == {}", &Message::kind, MATCHING_KIND),
          {U("{} = 2", &Message::kind), U("{} = 100", &Message::value), U("{} = 3", &SharedState::marker)});
      // The kernel answers; this process only has to stay alive. Meanwhile it announces itself to the sender (the
      // readiness handshake of the demos), so the sender's one frame leaves once this node's XDP program is up.
      const std::array sender{instance.cluster().position(peers[1].first)};
      (void) examples::ready::announce_until(instance, sender, [] { return false; }, BUDGET);
      return 0;
    }

    // The kernel's acknowledgement reaches a routine of the loop; the sender steps the loop until it arrives.
    bool got = false;
    instance.receive<Message>(std::true_type{}, [&](net::Position, Message &message) {
      std::cout << "Received packet: " << message.kind << " " << message.value << '\n';
      got = true;
    });
    if (!examples::ready::await(instance, instance.cluster().position(peers[0].first))) {
      std::cerr << "ack_kernel: the acknowledging peer never announced itself\n";
      return 2;
    }

    Message message = {MATCHING_KIND, SENT_VALUE};
    instance.backend().send(instance.cluster().position(peers[0].first), message);
    const auto give_up = std::chrono::steady_clock::now() + BUDGET;
    while (!got && std::chrono::steady_clock::now() < give_up) {
      (void) instance.step(100ms);
    }
    if (!got) {
      std::cerr << "ack_kernel: no acknowledgement within 5 s\n";
      return 2;
    }
    return 0;
  } catch (const examples::args::Usage &e) {
    std::cerr << e.what() << "\nusage: " << argv[0]
              << " <interface> name=ip name=ip (the first peer acknowledges in the kernel, the second sends)\n";
    return 1;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
