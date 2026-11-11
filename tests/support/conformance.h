#pragma once

// The shared rig of the backend contract: a numbered burst sent by a child process, and the assertions every
// backend must meet. It is a header so the UDP half runs in the unprivileged binary.
#include "backends/backend.h"
#include "backends/multicast.h"
#include "backends/one_sided.h"
#include "backends/remote_memory.h"
#include "commpass.h"
#include "meta/payload_tag.h"
#include "net/frame.h"
#include "system/nic/network_interface.h"
#include "two_process.h"
#include "utils/error.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <poll.h>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace test_support::conformance {

using namespace commpass;
using namespace std::chrono_literals;

struct Numbered {
  std::uint64_t n;
};

// The discovery of the two-process rigs is bounded. The library waits for its peers forever by default, so a peer
// process that died or stalled in its own init would hang the run in `recvfrom`. With the bound, `init` throws
// `EnvironmentError` (`peer-unreachable`) after ten seconds and names the missing peer. The test then drains the
// child's output, which says why.
constexpr std::chrono::milliseconds BOOTSTRAP_BOUND{10'000};
constexpr std::uint64_t BURST = 20;  // more than one poll's batch: a poll(8) must not lose the rest

struct Collect : public backends::FrameSink {
  std::set<std::uint64_t> seen;

  void operator()(net::Frame<> &frame) override {
    if (frame.tag() == meta::tag_of<Numbered>()) {
      seen.insert(frame.get<Numbered>().n);
    }
  }
};

// The sender. It gives the receiver a grace to enter its assertions, sends BURST frames in a tight loop, gives them
// a grace to leave, and exits 0.
inline int burst_sender(const char *interface, const Commpass::RemoteNodesList &peers, std::uint16_t port,
                        backends::Kind method, const std::string &destination) {
  Commpass sender = Commpass::init(
      interface, peers, Commpass::Options{.backend = method, .port = port, .bootstrap_timeout = BOOTSTRAP_BOUND});

  std::this_thread::sleep_for(500ms);
  for (std::uint64_t number = 0; number < BURST; ++number) {
    Numbered numbered{number};
    sender.backend().send(sender.cluster().position(destination), numbered);
  }

  std::this_thread::sleep_for(500ms);
  return 0;
}

/**
 * The fill ring's wake-up: `burst` frames at once, more than the receiver's fill ring holds, so the kernel drains it
 * and drops. Then, after `pause`, a trickle of `trickle` frames numbered from `burst`, one every millisecond: what a
 * receiver whose refill never woke the kernel would miss.
 */
inline int burst_then_trickle_sender(const char *interface, const Commpass::RemoteNodesList &peers, std::uint16_t port,
                                     backends::Kind method, const std::string &destination, std::uint64_t burst,
                                     std::uint64_t trickle, std::chrono::milliseconds pause) {
  Commpass sender = Commpass::init(
      interface, peers, Commpass::Options{.backend = method, .port = port, .bootstrap_timeout = BOOTSTRAP_BOUND});

  std::this_thread::sleep_for(500ms);
  for (std::uint64_t number = 0; number < burst; ++number) {
    Numbered numbered{number};
    (void) sender.backend().send(sender.cluster().position(destination), numbered);
    if (number % 64 == 63) {
      (void) sender.step(0ms);  // reap the completions: the burst outruns the ring otherwise
    }
  }

  std::this_thread::sleep_for(pause);
  for (std::uint64_t number = burst; number < burst + trickle; ++number) {
    Numbered numbered{number};
    (void) sender.backend().send(sender.cluster().position(destination), numbered);
    std::this_thread::sleep_for(1ms);
  }

  std::this_thread::sleep_for(500ms);
  return 0;
}

/** The size of each of the frames section's two bursts. */
constexpr std::uint64_t FRAMES_BURST = 24;

/**
 * Sends the burst of `conformance`, then the two bursts of the frames section, `FRAMES_BURST` each, a `pause` before
 * each. The second one is a trickle, one frame a millisecond. Their frames are numbered from BURST on.
 */
inline int conformance_sender(const char *interface, const Commpass::RemoteNodesList &peers, std::uint16_t port,
                              backends::Kind method, const std::string &destination,
                              std::chrono::milliseconds pause = 400ms) {
  Commpass sender = Commpass::init(
      interface, peers, Commpass::Options{.backend = method, .port = port, .bootstrap_timeout = BOOTSTRAP_BOUND});

  std::this_thread::sleep_for(500ms);
  for (std::uint64_t number = 0; number < BURST; ++number) {
    Numbered numbered{number};
    (void) sender.backend().send(sender.cluster().position(destination), numbered);
  }

  std::this_thread::sleep_for(pause);
  for (std::uint64_t number = BURST; number < BURST + FRAMES_BURST; ++number) {
    Numbered numbered{number};
    (void) sender.backend().send(sender.cluster().position(destination), numbered);
  }

  std::this_thread::sleep_for(pause);
  for (std::uint64_t number = BURST + FRAMES_BURST; number < BURST + (2 * FRAMES_BURST); ++number) {
    Numbered numbered{number};
    (void) sender.backend().send(sender.cluster().position(destination), numbered);
    std::this_thread::sleep_for(1ms);
  }

  std::this_thread::sleep_for(500ms);
  return 0;
}

// The same assertions for every backend. `readiness_fd()` becomes readable with frames pending, once
// `arm_readiness()` is called, and is acknowledged after. `poll(max)` delivers at most max and, over enough calls,
// exactly the burst. An idle poll returns 0 without blocking.
inline void conformance(Commpass &receiver) {
  backends::Backend &backend = receiver.backend();
  ASSERT_GE(backend.readiness_fd(), 0) << "every built-in backend has a readiness descriptor";

  // Wait for the descriptor to signal, or for the arm to find the frames itself.
  pollfd poll_entry{.fd = backend.readiness_fd(), .events = POLLIN, .revents = 0};
  const auto until = std::chrono::steady_clock::now() + 5s;
  int rc = 0;
  bool armed_found_work = false;
  while (rc == 0 && !armed_found_work && std::chrono::steady_clock::now() < until) {
    armed_found_work = backend.arm_readiness();
    if (!armed_found_work) {
      rc = ::poll(&poll_entry, 1, 100);
    }
  }
  ASSERT_TRUE(rc > 0 || armed_found_work) << "readiness never signalled with frames pending";
  if (rc > 0) {
    backend.acknowledge_readiness();
  }

  // Drain the burst, at most eight frames a poll.
  Collect sink;
  const auto give_up = std::chrono::steady_clock::now() + 5s;
  while (sink.seen.size() < BURST && std::chrono::steady_clock::now() < give_up) {
    const std::size_t delivered = backend.poll(8, sink);
    EXPECT_LE(delivered, 8U) << "poll(max) delivered more than max";
  }
  EXPECT_EQ(sink.seen.size(), BURST) << "frames lost: " << sink.seen.size() << " of " << BURST << " delivered";

  // With nothing pending, a poll returns at once.
  const auto idle_started = std::chrono::steady_clock::now();
  EXPECT_EQ(backend.poll(8, sink), 0U) << "an idle poll returns 0";
  EXPECT_LT(std::chrono::steady_clock::now() - idle_started, 50ms) << "an idle poll does not block";
}

// The capabilities by object. Each accessor returns null or an object whose shape holds here. The semantics of the
// objects belong to the specific tests (the UDP group test, the RDMA send-drain test, the data-path tests). The
// facade's `remote_memory()` and `one_sided()` agree with the backend's: each returns the same object, or throws
// `ConfigError` when the backend has none.
inline void conformance_capabilities(Commpass &receiver) {
  backends::Backend &backend = receiver.backend();
  Numbered last{BURST};

  if (const backends::Multicast *group = backend.multicast(); group != nullptr) {
    (void) group->is_group();
    EXPECT_NO_THROW((void) backend.multicast(last)) << "a multicast through the object";
  } else {
    EXPECT_NO_THROW((void) backend.multicast(last)) << "no object: the broadcast";
  }

  if (backends::RemoteMemory *memory = backend.remote_memory(); memory != nullptr) {
    EXPECT_GE(memory->slots(), 1U);
    EXPECT_GT(memory->buffer(0).size(), 0U) << "slot 0 is addressable";
    std::uint64_t word = 1;
    EXPECT_THROW(memory->write(receiver.cluster().self(), 0, word), LogicError)
        << "a write to self is refused before any slot is taken";
    EXPECT_EQ(&receiver.remote_memory(), memory);
  } else {
    EXPECT_THROW((void) receiver.remote_memory(), ConfigError);
  }

  if (backends::OneSided *plane = backend.one_sided(); plane != nullptr) {
    (void) plane->supported();
    EXPECT_NO_THROW((void) plane->words());
    EXPECT_EQ(&receiver.one_sided(), plane);
  } else {
    EXPECT_THROW((void) receiver.one_sided(), ConfigError);
  }
}

// A frame owns its slot. A receive whose update takes the frame as its third parameter takes the first `TAKEN`
// frames of a burst. While they are held:
// - no later frame lands in their slots (the backend re-posts a slot it owns, never one it does not),
// - the held frames read as they did after every later poll.
// Dropping the Helds on the loop thread hands the slots back: the held count is at zero and no release is counted
// as leaked. The receive path then delivers a second burst in full. The queue depths of the ring backends put a
// released slot thousands of frames away, so "seen again" is not asserted here.
struct Taking {
  static constexpr std::size_t TAKEN = 4;
  std::vector<net::Held> held;
  std::vector<std::uint64_t> taken_values;
  std::set<std::size_t> taken_slots;
  std::set<std::uint64_t> seen;
  std::size_t landed_in_a_held_slot{0};

  void operator()(Numbered &payload, net::Frame<> &frame) {
    seen.insert(payload.n);
    if (!held.empty() && taken_slots.contains(frame.slot())) {
      ++landed_in_a_held_slot;
    }

    if (held.size() < TAKEN && frame.takable()) {
      taken_slots.insert(frame.slot());
      taken_values.push_back(payload.n);
      held.push_back(frame.take());
    }
  }
};

inline void conformance_frames(Commpass &receiver) {
  backends::Backend &backend = receiver.backend();
  Taking taking;
  receiver.receive<Numbered>(
      std::true_type{}, [&taking](net::Position, Numbered &payload, net::Frame<> &frame) { taking(payload, frame); });

  const auto give_up = std::chrono::steady_clock::now() + 5s;
  while (taking.seen.size() < FRAMES_BURST && std::chrono::steady_clock::now() < give_up) {
    (void) receiver.step(10ms);
  }
  ASSERT_EQ(taking.seen.size(), FRAMES_BURST)
      << "frames lost while four were held: " << taking.seen.size() << " of " << FRAMES_BURST;
  ASSERT_EQ(taking.held.size(), Taking::TAKEN) << "the first frames were not takable";

  EXPECT_EQ(taking.landed_in_a_held_slot, 0U)
      << "a later frame landed in a held slot: the backend re-posted a slot it did not own";
  for (std::size_t i = 0; i < taking.held.size(); ++i) {
    EXPECT_EQ(taking.held[i].get<Numbered>().n, taking.taken_values[i]) << "a held frame changed under its holder";
  }
  EXPECT_EQ(backend.held_slots(), Taking::TAKEN);

  // A held frame is read, not re-sent: its slot would go to the TX ring (AF_XDP) or a re-send request (RDMA) while
  // the holder reads it. So a send of a held frame's packet throws `LogicError` (`held-frame-sent`) on every
  // backend, before anything is posted.
  try {
    (void) backend.send(receiver.cluster().position("s"), taking.held.front().packet());
    ADD_FAILURE() << "a held frame was re-sent";
  } catch (const LogicError &e) {
    EXPECT_EQ(e.code(), ErrorCode::HELD_FRAME_SENT) << e.what();
  }
  EXPECT_EQ(backend.held_slots(), Taking::TAKEN) << "the refusal released nothing";

  taking.held.clear();  // the releases, on the loop thread
  EXPECT_EQ(backend.held_slots(), 0U) << "the releases did not reach the backend";
  EXPECT_EQ(backend.stats().leaked_releases, 0U);

  const auto give_up_2 = std::chrono::steady_clock::now() + 5s;
  while (taking.seen.size() < 2 * FRAMES_BURST && std::chrono::steady_clock::now() < give_up_2) {
    (void) receiver.step(10ms);
  }
  EXPECT_EQ(taking.seen.size(), 2 * FRAMES_BURST)
      << "frames lost after the releases: " << taking.seen.size() << " of " << 2 * FRAMES_BURST;
}

}  // namespace test_support::conformance
