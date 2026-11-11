#include "backends/backend.h"
#include "backends/one_sided.h"
#include "commpass.h"
#include "meta/payload_tag.h"
#include "net/header/frame_header.h"
#include "net/header/gr_header.h"
#include "net/packet.h"
#include "rdma_access.h"
#include "rdma_rig.h"
#include "system/nic/network_interface.h"
#include "two_process.h"
#include "utils/error.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
// The two-process rig, shared with the passive-region test (tests/support/rdma_rig.h).
using Rig = test_support::RdmaRig;
using NoOp = test_support::RdmaNoOpSink;
using Quit = test_support::RdmaQuit;
constexpr std::uint64_t QUIT = test_support::RDMA_QUIT;

const char *test_iface() {
  return test_support::rdma_test_iface();
}

struct Beat {
  std::uint64_t number;
};

/** The peer of the re-send test: a frame from `a` carrying Beat 7 is what it waits for, then the rig's Quit. */
int beat_receiver(const std::string &iface, const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  Commpass node_b = Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = port});
  const net::Position a_position = node_b.cluster().position("a");

  bool seen = false;
  bool quit = false;
  node_b.receive<Beat>(std::true_type{}, [&](net::Position from, Beat &beat) {
    seen = seen || (from == a_position && beat.number == 7);
  });
  node_b.receive<Quit>(std::true_type{},
                       [&](net::Position, Quit &quit_message) { quit = quit || quit_message.magic == QUIT; });

  const auto give_up = std::chrono::steady_clock::now() + 30s;
  while (!quit && std::chrono::steady_clock::now() < give_up) {
    (void) node_b.step(100ms);
  }

  if (seen) {
    return 0;
  }
  return quit ? 2 : 4;
}
}  // namespace

// One drain routes every send-side completion to its owner. A posted one-sided read completes at the installed
// handler from poll().
TEST(RdmaSendDrain, OneSidedCompletionsReachTheHandlerFromPoll) {
  auto rig = Rig::make(13545, 13546);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (rig->plane == nullptr || !rig->plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  rig->install_handler();
  const std::uint16_t slot = rig->plane->post_read(rig->b_position, 0);
  ASSERT_TRUE(rig->poll_until([&] { return !rig->seen.empty(); }, 5s)) << "the completion never reached the handler";
  EXPECT_EQ(rig->seen[0].slot, slot);
  EXPECT_EQ(rig->seen[0].op, backends::OneSided::Op::READ);
  EXPECT_TRUE(rig->seen[0].ok);
  EXPECT_EQ(rig->finish(), 0);
}

// The loop ends an iteration on what poll() reports. A one-sided completion handed to the handler is an event of
// the backend, and the poll that delivered it must say so even when no frame arrived. A one-sided batch has no
// frames at all, so a poll that returns 0 keeps the loop spinning forever.
TEST(RdmaSendDrain, AReportedCompletionCountsAsAnEventOfPoll) {
  auto rig = Rig::make(13551, 13552);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (rig->plane == nullptr || !rig->plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  rig->install_handler();
  (void) rig->plane->post_read(rig->b_position, 0);
  NoOp sink;
  std::size_t reported_by = 0;
  const auto give_up = std::chrono::steady_clock::now() + 5s;
  while (rig->seen.empty() && std::chrono::steady_clock::now() < give_up) {
    reported_by = rig->a.backend().poll(8, sink);
  }

  ASSERT_FALSE(rig->seen.empty()) << "the completion never reached the handler";
  EXPECT_GE(reported_by, 1U) << "the poll that handed the completion to the handler reported no event";
  EXPECT_EQ(rig->finish(), 0);
}

// The cost of the send-queue drain on the RDMA poll. A poll drains the send queue on every poll while a one-sided
// operation is outstanding: the plane's handler must get those completions promptly. It also drains once after a
// post, in the first poll that delivers no frame. What the queue holds then is reaped (as a rule the previous
// post's completion). So on a latency-bound path the head drain's batch of 32 never fills and never stalls the
// critical path. Without the idle drain, the 33rd post would reap 32 completions at once, which costs 1-2 us at
// the 99th percentile of the VR example. An idle poll with no post since the last drain does not touch the send
// queue: a latency-bound spin still polls the receive queue alone.
TEST(RdmaSendDrain, AnIdlePollDrainsTheSendQueueOnceAfterAPostAndAOneSidedPostKeepsDraining) {
  auto rig = Rig::make(13555, 13556);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (rig->plane == nullptr || !rig->plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  rig->install_handler();
  NoOp sink;
  for (const auto settle = std::chrono::steady_clock::now() + 100ms; std::chrono::steady_clock::now() < settle;) {
    (void) rig->a.backend().poll(8, sink);  // whatever init left, reaped
  }

  const std::uint64_t before = rig->a.backend().stats().send_drains;
  for (int i = 0; i < 200; ++i) {
    (void) rig->a.backend().poll(8, sink);
  }
  EXPECT_EQ(rig->a.backend().stats().send_drains, before)
      << "an idle poll drained a send queue with no post since the last drain";

  Quit nothing{0};  // a plain send: the first idle poll after it drains once, the next ones do not drain again
  rig->a.backend().send(rig->b_position, nothing);
  const std::uint64_t after_send = rig->a.backend().stats().send_drains;
  (void) rig->a.backend().poll(8, sink);
  EXPECT_EQ(rig->a.backend().stats().send_drains, after_send + 1)
      << "the first idle poll after a post did not drain the send queue";

  for (int i = 0; i < 200; ++i) {
    (void) rig->a.backend().poll(8, sink);
  }
  EXPECT_EQ(rig->a.backend().stats().send_drains, after_send + 1)
      << "an idle poll drained again with no post since the last drain";

  (void) rig->plane->post_read(rig->b_position, 0);
  ASSERT_TRUE(rig->poll_until([&] { return !rig->seen.empty(); }, 5s));
  EXPECT_GT(rig->a.backend().stats().send_drains, after_send + 1)
      << "a poll with a one-sided post outstanding did not drain";

  const std::uint64_t after = rig->a.backend().stats().send_drains;
  for (int i = 0; i < 200; ++i) {
    (void) rig->a.backend().poll(8, sink);
  }
  EXPECT_EQ(rig->a.backend().stats().send_drains, after)
      << "the queue kept being drained after its completion was reaped";
  EXPECT_EQ(rig->finish(), 0);
}

/** The peer of the skip test: it echoes every Beat from its loop until the rig's Quit. */
int beat_echo(const std::string &iface, const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  Commpass node_b = Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = port});
  bool quit = false;
  node_b.receive<Beat>(std::true_type{},
                       [&](net::Position from, Beat &beat) { (void) node_b.backend().send(from, beat); });
  node_b.receive<Quit>(std::true_type{},
                       [&](net::Position, Quit &quit_message) { quit = quit || quit_message.magic == QUIT; });

  const auto give_up = std::chrono::steady_clock::now() + 30s;
  while (!quit && std::chrono::steady_clock::now() < give_up) {
    (void) node_b.step(100ms);
  }
  return quit ? 0 : 4;
}

// The other half of the rule: a poll that delivers a frame skips the drain (the frames come first; the next idle
// poll takes it). `a` posts, lets the echo land without polling, and posts again. The poll that delivers, with
// two posts uncounted, must not drain, whether it carries one echo or both. On soft-RoCE the peer's answer can
// beat the gap between `a`'s post and its poll. Across the two polls and the idle one after them the drain runs
// exactly once.
TEST(RdmaSendDrain, APollThatDeliversAFrameSkipsTheDrain) {
  auto rig = Rig::make(13557, 13558, {}, beat_echo);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  NoOp sink;
  for (const auto settle = std::chrono::steady_clock::now() + 100ms; std::chrono::steady_clock::now() < settle;) {
    (void) rig->a.backend().poll(8, sink);
  }

  Beat beat{1};
  EXPECT_TRUE(rig->a.backend().send(rig->b_position, beat));
  std::this_thread::sleep_for(100ms);  // the echo is in a's receive queue; nobody polled
  beat.number = 2;
  EXPECT_TRUE(rig->a.backend().send(rig->b_position, beat));  // two posts uncounted by any drain

  const std::uint64_t before = rig->a.backend().stats().send_drains;
  const std::size_t first = rig->a.backend().poll(8, sink);  // the first echo, and the second when the peer was quick
  EXPECT_GE(first, 1U) << "the first echo was not delivered";
  EXPECT_EQ(rig->a.backend().stats().send_drains, before) << "a poll that delivered a frame drained the send queue";

  std::this_thread::sleep_for(100ms);  // the second echo lands, unless the first poll took it
  const std::size_t second = rig->a.backend().poll(8, sink);
  EXPECT_EQ(first + second, 2U) << "the two echoes were not delivered by the two polls";
  if (second > 0) {
    EXPECT_EQ(rig->a.backend().stats().send_drains, before) << "a poll that delivered a frame drained the send queue";
  } else {
    EXPECT_EQ(rig->a.backend().stats().send_drains, before + 1) << "the idle poll after a post did not drain";
  }

  (void) rig->a.backend().poll(8, sink);  // idle either way: the one drain the posts earned, or nothing more
  EXPECT_EQ(rig->a.backend().stats().send_drains, before + 1)
      << "the drain did not run exactly once across the deliveries and the idle poll after them";
  EXPECT_EQ(rig->finish(), 0);
}

// The one drain runs the plane's handler from inside a blocking verb's wait, and the handler may post
// (one_sided.h). But a blocking verb from inside it would nest a second wait on the backend's one await state. The
// outer wait would then return with the inner one's result. So the verb throws `LogicError` (`nested-wait`).
TEST(RdmaSendDrain, ABlockingVerbInsideACompletionHandlerIsRefusedByCode) {
  auto rig = Rig::make(13557, 13558);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (rig->plane == nullptr || !rig->plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  std::optional<ErrorCode> code;
  int handled = 0;
  rig->plane->set_completion_handler([&](const backends::OneSided::Completion &) {
    ++handled;
    try {
      (void) rig->a.one_sided().read_word(rig->b_position, 2);  // nested inside the cas below's wait
    } catch (const LogicError &error) {
      code = error.code();
    }
  });

  // The posted read's completion reaches the handler from the drain the blocking cas spins in. Soft-RoCE takes tens
  // of microseconds, and the post's head drain runs at once. The loop makes a few attempts in case the completion
  // ever beats the cas.
  for (int attempt = 0; attempt < 20 && !code.has_value(); ++attempt) {
    (void) rig->plane->post_read(rig->b_position, 0);
    (void) rig->a.one_sided().cas_word(rig->b_position, 1, 0, 0);
  }
  ASSERT_GT(handled, 0) << "the posted read's completion never reached the handler";
  EXPECT_EQ(code, ErrorCode::NESTED_WAIT) << "a blocking verb inside the handler was not refused";

  // The outer wait's state is intact: a blocking verb afterwards works.
  rig->plane->set_completion_handler([](const backends::OneSided::Completion &) {});
  EXPECT_NO_THROW((void) rig->a.one_sided().read_word(rig->b_position, 1));
  EXPECT_EQ(rig->finish(), 0);
}

// A blocking convenience awaits its own slot through the same drain; the handler never sees that slot.
TEST(RdmaSendDrain, ABlockingAtomicCompletesBesideAnInstalledHandler) {
  auto rig = Rig::make(13547, 13548);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (rig->plane == nullptr || !rig->plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  rig->install_handler();
  rig->a.one_sided().write_word(rig->b_position, 1, 7);
  EXPECT_EQ(rig->a.one_sided().read_word(rig->b_position, 1), 7U);
  EXPECT_TRUE(rig->seen.empty()) << "an awaited slot reached the handler";
  EXPECT_EQ(rig->finish(), 0);
}

// A passive read completes while a one-sided operation is in flight, and the one-sided completion is neither lost
// nor counted foreign: it reaches the handler later.
TEST(RdmaSendDrain, APassiveReadCompletesWhileOneSidedOperationsAreInFlight) {
  auto rig = Rig::make(13549, 13550);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (rig->plane == nullptr || !rig->plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  rig->install_handler();
  const std::uint16_t slot = rig->plane->post_read(rig->b_position, 0);
  rig->a.remote_memory().read(rig->b_position, 0, 0,
                              8);  // returns when its own completion is reaped, whatever else the drain met

  ASSERT_TRUE(rig->poll_until([&] { return !rig->seen.empty(); }, 5s));
  EXPECT_EQ(rig->seen[0].slot, slot);
  EXPECT_EQ(rig->a.backend().stats().foreign_completions, 0U);
  EXPECT_EQ(rig->finish(), 0);
}

// An errored receive completion is counted, its slot re-posted, nothing delivered: never a throw out of poll. The
// completion is synthesised on slot 5 while that slot's real post is still in the shared receive queue. So the
// repost here puts the slot there a second time. That is an artefact of the synthesis: a real errored
// completion consumed its post. It is harmless to the rig, which is torn down before the second post could
// complete. The assertion reads the pending bit the repost sets.
TEST(RdmaSendDrain, AnErroredReceiveCompletionIsCountedAndReposted) {
  auto rig = Rig::make(13559, 13560);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());

  struct Counting : public backends::FrameSink {
    int frames{0};

    void operator()(net::Frame<> & /*frame*/) override { ++frames; }
  } sink;

  test_support::RdmaAccess::receive_completion(backend, 5, IBV_WC_WR_FLUSH_ERR, rig->b_position, sink);
  EXPECT_EQ(sink.frames, 0);
  EXPECT_EQ(backend.stats().receive_errors, 1U);
  EXPECT_TRUE(test_support::RdmaAccess::receive_slot_pending(backend, 5)) << "the slot was not re-posted";
  EXPECT_EQ(rig->finish(), 0);
}

// Marking the peer unreachable is pinned by killed_peer_test.cpp.
TEST(RdmaSendDrain, AFailedSendCompletionIsCountedAndFreesItsSlot) {
  auto rig = Rig::make(13561, 13562);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  const auto packet = backend.create_packet(rig->b_position, 8);  // a SEND slot, acquired
  const std::size_t slot = test_support::RdmaAccess::send_slot_of(backend, packet);
  test_support::RdmaAccess::send_completion(backend, slot, IBV_WC_RETRY_EXC_ERR, rig->b_position);

  EXPECT_EQ(backend.stats().send_errors, 1U);
  EXPECT_TRUE(test_support::RdmaAccess::send_slot_free(backend, slot)) << "the slot of a failed send was not freed";
  EXPECT_EQ(rig->finish(), 0);
}

// The multicast group's repost honours the pending bit, as the UC repost does: a slot already posted to the group
// is not posted twice. Skipped where the backend has no group (rxe).
TEST(RdmaSendDrain, AGroupSlotAlreadyPendingIsNotRepostedTwice) {
  auto rig = Rig::make(13563, 13564);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  if (!test_support::RdmaAccess::has_group(backend)) {
    GTEST_SKIP() << "no multicast group on " << test_iface();
  }

  const std::size_t slot = test_support::RdmaAccess::first_group_slot(backend);
  test_support::RdmaAccess::repost_receive(backend, slot);  // sets the bit if it was clear; a no-op if it was set
  const std::uint64_t once = test_support::RdmaAccess::group_reposts(backend);
  test_support::RdmaAccess::repost_receive(backend, slot);  // pending now, whatever it was before

  EXPECT_EQ(test_support::RdmaAccess::group_reposts(backend), once) << "a pending group slot was posted again";
  EXPECT_TRUE(test_support::RdmaAccess::receive_slot_pending(backend, slot));
  EXPECT_EQ(rig->finish(), 0);
}

// The channel holds an MLD membership for the group from a socket on the cluster interface. A switch with
// multicast snooping then learns a listener and forwards the group's frames. The kernel lists the membership in
// /proc/net/igmp6: the interface, then the group as thirty-two hex digits.
TEST(RdmaSendDrain, TheGroupHoldsAnMldMembership) {
  auto rig = Rig::make(13573, 13574);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  if (!test_support::RdmaAccess::has_group(backend)) {
    GTEST_SKIP() << "no multicast group on " << test_iface();
  }

  EXPECT_TRUE(test_support::RdmaAccess::group_membership_held(backend)) << "the channel's membership socket";

  const std::string group = test_support::RdmaAccess::group_hex(backend);
  std::ifstream memberships("/proc/net/igmp6");
  std::string line;
  bool listed = false;
  while (std::getline(memberships, line)) {
    if (line.contains(test_iface()) && line.contains(group)) {
      listed = true;
    }
  }

  EXPECT_TRUE(listed) << "the kernel does not list the group " << group << " on " << test_iface();
  EXPECT_EQ(rig->finish(), 0);
}

// A frame received through the multicast group starts after the GRH the fabric prepended. Its re-send (an ack, an
// echo) goes out from the frame header on: a slice inside its slot, which the arena refuses to name a slot
// ("Buffer not aligned"). So the backend names the slot itself. Here a receive slot of `a` is dressed as such a
// frame: the group's headers, `a`'s position, a Beat. It is re-sent to b, which receives a plain frame from `a`.
TEST(RdmaSendDrain, AFrameReSentFromInsideItsSlotGoesOutUnderItsSlot) {
  auto rig = Rig::make(13575, 13576, {}, beat_receiver);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  // The top of the receive area: the group's slot where there is a group, an idle slot of the shared queue on
  // soft-RoCE. Nothing is sent to `a` during the test.
  const std::size_t slot = test_support::RdmaAccess::first_group_slot(backend);
  using GroupHeaders = net::HeadersTuple<net::GRHeader, net::FrameHeader>;
  auto packet = net::Packet<mem::ViewBuffer>::create<GroupHeaders>(
      test_support::RdmaAccess::receive_buffer(backend, slot).slice(0, GroupHeaders::size + sizeof(Beat)));
  net::frame_header(packet) = net::FrameHeader{};
  net::frame_header(packet).set_tag(meta::tag_of<Beat>()).set_sender(rig->a.cluster().self()).set_length(sizeof(Beat));
  packet.get_body<Beat>() = Beat{7};

  EXPECT_TRUE(test_support::RdmaAccess::transmit(backend, rig->b_position, packet))
      << "the re-send from inside the slot was refused";
  EXPECT_EQ(rig->finish(), 0) << "the peer did not receive the Beat as a frame from a";
}

// The RC pairs allow ATOMIC_SLOTS_PER_TARGET operations in flight to one target: the landing ring's depth. With
// max_rd_atomic 1 the NIC serialises them (correct but slow), and a fourth outstanding read on some devices
// completes with an error.
TEST(RdmaSendDrain, FourOneSidedReadsToOnePeerCompleteTogether) {
  auto rig = Rig::make(13577, 13578);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (rig->plane == nullptr || !rig->plane->supported()) {
    GTEST_SKIP() << "no one-sided plane on " << test_iface();
  }

  rig->install_handler();
  std::vector<std::uint16_t> slots;
  slots.reserve(4);
  for (int i = 0; i < 4; ++i) {
    slots.push_back(rig->plane->post_read(rig->b_position, 0));
  }

  ASSERT_TRUE(rig->poll_until([&] { return rig->seen.size() == 4; }, 5s))
      << "only " << rig->seen.size() << " of 4 completed";
  for (const auto &completion : rig->seen) {
    EXPECT_TRUE(completion.ok);
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  EXPECT_EQ(test_support::RdmaAccess::max_rd_atomic(backend, rig->b_position),
            backends::rdma::BaseContext::ATOMIC_SLOTS_PER_TARGET);
  EXPECT_EQ(rig->finish(), 0);
}

namespace {
struct Probe {
  std::uint64_t value;
};
}  // namespace

// A post does not drain the send completion queue at its head every time: that would be one `ibv_poll_cq` per
// packet on the ping-pong's path. It drains once per batch of posts, so a batch of completions is reaped in one
// poll.
TEST(RdmaSendDrain, ATransmitDrainsTheSendQueueOncePerBatchOfPostsNotEveryPost) {
  auto rig = Rig::make(13579, 13580);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  Probe probe{1};
  const std::uint64_t before = backend.stats().send_drains;
  for (std::size_t i = 0; i < backends::rdma::Backend::DRAIN_EVERY_POSTS; ++i) {
    EXPECT_TRUE(backend.send(rig->b_position, probe));
  }
  EXPECT_EQ(backend.stats().send_drains, before) << "a post drained the send queue before the batch was full";

  std::this_thread::sleep_for(50ms);  // every completion of the batch has arrived
  EXPECT_TRUE(backend.send(rig->b_position, probe));
  EXPECT_EQ(backend.stats().send_drains, before + 1) << "the post that fills the batch did not drain";
  EXPECT_EQ(test_support::RdmaAccess::send_free_count(backend), mem::BufferedArena::SEND_BUFFERS - 1)
      << "the batch's slots were not freed by that one drain (the last send is in flight)";
  EXPECT_EQ(rig->finish(), 0);
}

// The safety net of the batched drain: a send pool running low drains at the next post whatever the batch count.
// The pool runs low when a caller holds slots or completions are late. So a sender never meets `capacity` with
// completions pending.
TEST(RdmaSendDrain, ATransmitDrainsTheSendQueueWhenTheSendPoolRunsLow) {
  auto rig = Rig::make(13581, 13582);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  std::vector<net::Packet<mem::ViewBuffer>> held;
  held.reserve(mem::BufferedArena::SEND_BUFFERS - backends::rdma::Backend::DRAIN_EVERY_POSTS);
  for (std::size_t i = 0; i < mem::BufferedArena::SEND_BUFFERS - backends::rdma::Backend::DRAIN_EVERY_POSTS; ++i) {
    held.push_back(backend.create_packet(rig->b_position, 8));
  }

  const std::uint64_t before = backend.stats().send_drains;
  Probe probe{2};
  EXPECT_TRUE(backend.send(rig->b_position, probe));  // the pool is below the batch size: the post drains
  EXPECT_EQ(backend.stats().send_drains, before + 1) << "a post with the send pool low did not drain";
  EXPECT_EQ(rig->finish(), 0);
}

// The refusal path of a post. This node's UC pair to the peer is moved back to RESET. A provider that checks the
// state at the post (rxe) refuses it. The frame must then be dropped, counted and its slot freed: never thrown,
// never leaked. A provider that accepts the post and flushes it later (the mlx drivers) has nothing to pin here.
TEST(RdmaSendDrain, ARefusedPostDropsTheFrameAndFreesItsSlot) {
  auto rig = Rig::make(13583, 13584);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  ASSERT_TRUE(test_support::RdmaAccess::reset_uc_pair(backend, rig->b_position));
  auto packet = backend.create_packet(rig->b_position, 8);
  const std::size_t slot = test_support::RdmaAccess::send_slot_of(backend, packet);
  const std::uint64_t drops = backend.stats().send_drops;

  const bool sent = backend.send(rig->b_position, packet);
  if (sent) {
    rig->finish_after_error();
    GTEST_SKIP() << "the provider accepts a post on a pair in RESET and flushes it: no refusal to pin on "
                 << test_iface();
  }

  EXPECT_EQ(backend.stats().send_drops, drops + 1) << "the refusal was not counted";
  EXPECT_TRUE(test_support::RdmaAccess::send_slot_free(backend, slot)) << "the refused frame's slot was not freed";
  rig->finish_after_error();  // the pair is in RESET: no Quit can cross it
}

// The same on a broadcast whose every post is refused: the fan-out is disarmed and the slot freed at once, since no
// completion will ever come.
TEST(RdmaSendDrain, ARefusedBroadcastFreesTheSlotAtOnce) {
  auto rig = Rig::make(13585, 13586);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  ASSERT_TRUE(test_support::RdmaAccess::reset_uc_pair(backend, rig->b_position));
  auto packet = backend.create_packet(8);
  const std::size_t slot = test_support::RdmaAccess::send_slot_of(backend, packet);
  const std::uint64_t drops = backend.stats().send_drops;

  const bool sent = backend.broadcast(packet);
  if (sent) {
    rig->finish_after_error();
    GTEST_SKIP() << "the provider accepts a post on a pair in RESET and flushes it: no refusal to pin on "
                 << test_iface();
  }

  EXPECT_EQ(backend.stats().send_drops, drops + 1);
  EXPECT_TRUE(test_support::RdmaAccess::send_slot_free(backend, slot))
      << "the slot of an all-refused broadcast was not freed";
  EXPECT_EQ(test_support::RdmaAccess::send_fanout_pending(backend, slot), 0U) << "the fan-out was left armed";
  rig->finish_after_error();
}

namespace {
struct Pace {
  std::uint32_t number;
};

// The peer of the blocking-loop test sends a Pace every 20 ms until the Quit, then exits 0. It exits 4 when no Quit
// came within 30 s.
int rdma_pacer(const std::string &iface, const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  Commpass node_b = Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = port});
  const net::Position a_position = node_b.cluster().position("a");

  NoOp sink;
  const auto give_up = std::chrono::steady_clock::now() + 30s;
  std::uint32_t number = 0;
  while (!sink.quit && std::chrono::steady_clock::now() < give_up) {
    Pace pace{number++};
    (void) node_b.backend().send(a_position, pace);
    const auto next = std::chrono::steady_clock::now() + 20ms;
    while (!sink.quit && std::chrono::steady_clock::now() < next) {
      (void) node_b.backend().poll(8, sink);
    }
  }
  return sink.quit ? 0 : 4;
}
}  // namespace

// The RDMA wait is an option: `SystemConfiguration::power_level = LOW_POWER` makes the loop block on the
// completion channel. A channel event armed and never read can be left behind when the loop stops. That must hold
// nothing. The kernel discards a queue's unread events when the queue is destroyed, and every event the loop
// reads is acknowledged at once. (ibv_destroy_cq waits for the acknowledgement of every event read, which is
// where a shutdown would hang.) The event is manufactured here. The shutdown must neither hang (the test's
// timeout) nor log a failed destroy. The property holds without a destructor that drains the channel first.
TEST(RdmaSendDrain, ABlockingRdmaLoopsLeftoverEventDoesNotHoldTheShutdown) {
  auto rig =
      Rig::make(13591, 13592, Commpass::Options{.system = {.power_level = async::Policy::LOW_POWER}}, rdma_pacer);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  EXPECT_EQ(backend.idle_policy(), async::Policy::LOW_POWER) << "the option reaches the backend";

  int seen = 0;
  rig->a.receive<Pace>(true, [&](net::Position, Pace &) {
    if (++seen == 5) {
      rig->a.stop();
    }
  });
  rig->a.run();  // blocks on the completion channel between the frames
  EXPECT_EQ(seen, 5);

  // An event left in the channel at shutdown, manufactured: arm the channel and let the next frame's completion
  // raise the event nobody reads.
  (void) test_support::RdmaAccess::arm(backend);
  const auto until = std::chrono::steady_clock::now() + 2s;
  while (!test_support::RdmaAccess::channel_has_event(backend) && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(5ms);
  }
  ASSERT_TRUE(test_support::RdmaAccess::channel_has_event(backend)) << "the pacer's frame raised no event";

  const int peer = rig->finish();
  testing::internal::CaptureStdout();
  rig.reset();  // the destructors, with the event still unread: the queues destroy, the event goes with them
  const std::string captured = testing::internal::GetCapturedStdout();
  EXPECT_EQ(captured.find("ibv_destroy_cq failed"), std::string::npos) << "the queue did not destroy: " << captured;
  EXPECT_EQ(peer, 0);
}

// The byte-order probe uses the plane's last word, which no register ever gets, and leaves it zero. Data word 0
// belongs to a register, and the peer's probe could overwrite it under a test.
TEST(RdmaSendDrain, TheByteOrderProbeUsesThePlanesLastWordAndLeavesItZero) {
  EXPECT_EQ(backends::rdma::BaseContext::PROBE_WORD, backends::rdma::BaseContext::ATOMIC_DATA_WORDS - 1);
  EXPECT_EQ(backends::rdma::BaseContext::REGISTER_WORDS, backends::rdma::BaseContext::ATOMIC_DATA_WORDS - 1);

  auto rig = Rig::make(13593, 13594);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  EXPECT_EQ(backend.read_word(rig->b_position, 0), 0U) << "word 0 is a register's; the probe must not touch it";
  EXPECT_EQ(test_support::RdmaAccess::local_atomic_word(backend, backends::rdma::BaseContext::PROBE_WORD), 0U)
      << "the probe restores its word";

  // A peer advertises REGISTER_WORDS, so its probe's word is outside the plane it offers: a read of it throws
  // `LogicError` (`out-of-range`).
  try {
    (void) backend.read_word(rig->b_position, backends::rdma::BaseContext::PROBE_WORD);
    FAIL() << "the peer's probe word is not a register's";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::OUT_OF_RANGE);
  }

  EXPECT_EQ(rig->a.one_sided_words_left(), backends::rdma::BaseContext::REGISTER_WORDS);
  EXPECT_EQ(rig->finish(), 0);
}

// The batched drain's low-water rule reads the receive pool as well as the send pool. The receive pool is held
// too, by the received frames a caller retains or re-sends until their RETX completion is reaped. So it runs low
// the same way and drains the same way.
TEST(RdmaSendDrain, ATransmitDrainsTheSendQueueWhenTheReceivePoolRunsLow) {
  auto rig = Rig::make(13595, 13596);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  const std::size_t held = mem::BufferedArena::RECEIVE_BUFFERS - (backends::rdma::Backend::DRAIN_EVERY_POSTS - 1);
  test_support::RdmaAccess::hold_receive_slots(backend, held);
  EXPECT_LT(test_support::RdmaAccess::receive_free_count(backend), backends::rdma::Backend::DRAIN_EVERY_POSTS);

  const std::uint64_t before = backend.stats().send_drains;
  Probe probe{3};
  EXPECT_TRUE(backend.send(rig->b_position, probe));  // the receive pool is below the batch size: the post drains
  EXPECT_EQ(backend.stats().send_drains, before + 1) << "a post with the receive pool low did not drain";

  test_support::RdmaAccess::release_receive_slots(backend, held);
  EXPECT_EQ(rig->finish(), 0);
}
