#pragma once

#include "commpass.h"
#include "net/position.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <span>

/*
 * The readiness handshake of the demos, in the programs' layer. A demo that sends once a fixed time after init races
 * two things. One is the receiver's XDP attach, which flaps the link on the mlx4 driver. The other is the start skew
 * between nodes. A frame lost there is lost for good. So the receiver announces itself to its senders until it is done
 * or a budget ends. A sender sends only once it has heard the receiver. This is the shape of pingpong's handshake,
 * shared by `receive.cpp`, `ack_kernel.cpp` and `quorum_kernel.cpp`.
 */

/** The demos' readiness handshake: the receiver announces, the sender waits to hear it. */
namespace examples::ready {

/** The announcement: its own payload type, so its frames never reach a demo's routines. */
struct Ready {
  std::uint64_t magic;
};

/** The announcement's mark: the bytes `READY!!"`. Pingpong's own handshake uses another mark, `READY!!!`. */
inline constexpr std::uint64_t MAGIC = 0x5245414459212122ULL;

/** The period of the announcements, and of a waiting sender's loop steps. */
inline constexpr auto EVERY = std::chrono::milliseconds(100);

/** How long either side waits by default. */
inline constexpr auto BUDGET = std::chrono::seconds(30);

/**
 * Runs the receiver's side: announces to every sender once per `EVERY` and steps the instance's loop in between, until
 * `done()` holds or `budget` ends. The routines registered before this call run meanwhile.
 * \return `done()` at the return.
 */
inline bool announce_until(commpass::Commpass &instance, std::span<const commpass::net::Position> senders,
                           const std::function<bool()> &done, std::chrono::milliseconds budget = BUDGET) {
  const auto give_up = std::chrono::steady_clock::now() + budget;
  while (!done() && std::chrono::steady_clock::now() < give_up) {
    for (const commpass::net::Position sender : senders) {
      Ready announce{MAGIC};
      (void) instance.backend().send(sender, announce);  // the next announce makes up for a refused send
    }
    (void) instance.step(EVERY);
  }
  return done();
}

/**
 * Runs the sender's side: steps the loop until a Ready from `receiver` arrives. It registers a routine for the Ready
 * frames (their own type: they never reach the demo's routines), one per call, and the routine stays. A demo awaiting
 * several receivers on one instance should therefore await them in turn, not call this per receiver at once.
 * \return whether the receiver was heard within `budget`.
 */
inline bool await(commpass::Commpass &instance, commpass::net::Position receiver,
                  std::chrono::milliseconds budget = BUDGET) {
  bool heard = false;
  instance.receive<Ready>([](commpass::net::Position, const Ready &ready) { return ready.magic == MAGIC; },
                          [&](commpass::net::Position from, Ready &) {
                            if (from == receiver) {
                              heard = true;
                            }
                          });

  const auto give_up = std::chrono::steady_clock::now() + budget;
  while (!heard && std::chrono::steady_clock::now() < give_up) {
    (void) instance.step(EVERY);
  }
  return heard;
}

}  // namespace examples::ready
