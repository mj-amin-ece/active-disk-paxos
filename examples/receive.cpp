#include "args.h"
#include "commpass.h"
#include "fatal.h"
#include "ready.h"
#include "utils/error.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <thread>

/*
 * receive: the smallest multi-node demo. The first peer registers a user-space quorum of two. The other two send it
 * one Message each, the second a second later. When the quorum is reached the receiver prints the message and exits.
 * It shows `Commpass::quorum`, `Backend::send` and the demos' readiness handshake. Run:
 * `receive <interface> name=ip name=ip name=ip` (the first peer receives). It prints
 * `Discovery completed; backend: K` and, on the receiver, `Received packet with a=A and b=B`.
 */

using namespace commpass;
using namespace std::chrono_literals;

namespace {
/** The second sender waits this long after the receiver's announcement, so the quorum closes on its packet. */
constexpr auto SECOND_SENDER_DELAY = 1s;
}  // namespace

/** What a sender sends: `sender` is the sender's list index plus one, `value` is 2. */
struct Message {
  int sender;
  int value;
};

/** A shared state the routines could use: created to show `create_state`, read by nothing. */
struct SharedState : public commpass::State {
  int untouched;
};

/** Parses the command line and calls `init`. The receiver then registers its quorum and announces itself until it
 * is reached. A sender waits for the announcement and sends one Message. */
int main(int argc, char **argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    if (argc < 2) {
      throw examples::args::Usage("missing <interface>");
    }
    const auto peers = examples::args::parse_peers(examples::args::words_from(argc, argv, 2), 3);
    Commpass instance = Commpass::init(argv[1], peers);
    // A script reads the backend from this line.
    std::cout << "Discovery completed; backend: " << backends::to_string(instance.backend_kind()) << '\n';
    // A state the routines could share.
    [[maybe_unused]] const auto state = instance.create_state<SharedState>();
    const std::size_t my_index = examples::args::index_of(peers, instance.local_system().name());

    if (my_index == 0) {
      bool reached = false;
      instance.quorum<Message>(2, std::true_type{}, [&](net::Position, Message &message) {
        std::cout << "Received packet with a=" << message.sender << " and b=" << message.value << '\n';
        reached = true;
      });
      // Announce to the senders until the quorum is reached (the demos' readiness handshake).
      const std::array senders{instance.cluster().position(peers[1].first),
                               instance.cluster().position(peers[2].first)};
      return examples::ready::announce_until(instance, senders, [&] { return reached; }) ? 0 : 2;
    }

    // A sender: it waits for the receiver's announcement, then sends its one Message.
    if (!examples::ready::await(instance, instance.cluster().position(peers[0].first))) {
      std::cerr << "receive: the receiver never announced itself\n";
      return 2;
    }
    if (my_index != 1) {
      std::this_thread::sleep_for(SECOND_SENDER_DELAY);
    }
    Message message{.sender = static_cast<int>(my_index) + 1, .value = 2};
    instance.backend().send(instance.cluster().position(peers[0].first), message);
    return 0;
  } catch (const examples::args::Usage &e) {
    std::cerr << e.what() << "\nusage: " << argv[0]
              << " <interface> name=ip name=ip name=ip (the first peer receives, the others send)\n";
    return 1;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
