// The one-sided landing-slot bookkeeping, exercised without a device: the ring is pure state. It is what makes an
// abandoned RDMA operation harmless, since a completion identifies the operation and not merely the word it lands
// in. See docs/internal/internals/backends.md#atomic-word-plane.
#include "backends/rdma/context/base_context.h"
#include "backends/rdma/context/landing_ring.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <set>

using commpass::ErrorCode;
using commpass::LogicError;
using commpass::backends::rdma::BaseContext;
using commpass::backends::rdma::LandingRing;
using commpass::backends::rdma::WorkRequestID;

namespace {
LandingRing make_ring() {
  return LandingRing{BaseContext::ATOMIC_TARGETS, BaseContext::ATOMIC_SLOTS_PER_TARGET};
}
}  // namespace

TEST(LandingRing, GlobalSlotIdIsTargetTimesWidthPlusIndex) {
  LandingRing ring = make_ring();
  EXPECT_EQ(ring.targets(), BaseContext::ATOMIC_TARGETS);
  EXPECT_EQ(ring.slots(), BaseContext::ATOMIC_SCRATCH_WORDS);

  // Every slot a target hands out lies inside that target's window, and the
  // ring holds them all at once.
  std::set<std::uint16_t> seen;
  for (std::size_t index = 0; index < BaseContext::ATOMIC_SLOTS_PER_TARGET; ++index) {
    const auto ticket = ring.acquire(7, WorkRequestID::ATOMIC_READ);
    // Target 7's slots are the eighth block of the ring: from seven blocks in, up to eight.
    EXPECT_GE(ticket.slot, 7 * BaseContext::ATOMIC_SLOTS_PER_TARGET);
    EXPECT_LT(ticket.slot, 8 * BaseContext::ATOMIC_SLOTS_PER_TARGET);
    seen.insert(ticket.slot);
  }
  EXPECT_EQ(seen.size(), BaseContext::ATOMIC_SLOTS_PER_TARGET);
  EXPECT_EQ(ring.in_flight_for(7), BaseContext::ATOMIC_SLOTS_PER_TARGET);
}

TEST(LandingRing, AcquireToExhaustionThrows) {
  LandingRing ring = make_ring();
  for (std::size_t index = 0; index < BaseContext::ATOMIC_SLOTS_PER_TARGET; ++index) {
    EXPECT_NO_THROW((void) ring.acquire(3, WorkRequestID::ATOMIC_CAS));
  }

  // The code is the contract. A driver catches this one and skips the one target, while every other throw out of
  // a post means the operation was never viable.
  try {
    (void) ring.acquire(3, WorkRequestID::ATOMIC_CAS);
    FAIL() << "a fifth acquire on a full ring";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::LANDING_RING_EXHAUSTED);
  }

  // A distinct target is unaffected: that is the point of a ring per target.
  EXPECT_NO_THROW((void) ring.acquire(4, WorkRequestID::ATOMIC_CAS));
}

TEST(LandingRing, ExhaustionIsRelievedByCompletion) {
  LandingRing ring = make_ring();
  LandingRing::Ticket first{};
  for (std::size_t index = 0; index < BaseContext::ATOMIC_SLOTS_PER_TARGET; ++index) {
    const auto ticket = ring.acquire(0, WorkRequestID::ATOMIC_READ);
    if (index == 0) {
      first = ticket;
    }
  }

  try {
    (void) ring.acquire(0, WorkRequestID::ATOMIC_READ);
    FAIL() << "the ring was full";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::LANDING_RING_EXHAUSTED);
  }

  EXPECT_TRUE(ring.complete(first.slot, first.generation).live);
  EXPECT_NO_THROW((void) ring.acquire(0, WorkRequestID::ATOMIC_READ));
}

TEST(LandingRing, FreeThenReacquireBumpsTheGeneration) {
  LandingRing ring = make_ring();
  const auto first = ring.acquire(2, WorkRequestID::ATOMIC_READ);
  const auto reaped = ring.complete(first.slot, first.generation);
  EXPECT_TRUE(reaped.live);
  EXPECT_EQ(reaped.kind, WorkRequestID::ATOMIC_READ);
  EXPECT_EQ(reaped.target, 2U);

  const auto second = ring.acquire(2, WorkRequestID::WRITE_1S);
  EXPECT_EQ(second.slot, first.slot);              // same slot, reused
  EXPECT_NE(second.generation, first.generation);  // a different operation
  EXPECT_NE(second.generation, 0U);                // 0 is the two-sided wr_id's generation

  // The whole point: the first operation's completion, arriving now, is not
  // the second operation's answer and must not be reported as one.
  EXPECT_FALSE(ring.inspect(first.slot, first.generation).live);
  EXPECT_TRUE(ring.in_flight(second.slot));
}

TEST(LandingRing, StaleAndDuplicateCompletionsAreToleratedNotThrown) {
  LandingRing ring = make_ring();
  const auto ticket = ring.acquire(1, WorkRequestID::ATOMIC_CAS);
  EXPECT_TRUE(ring.complete(ticket.slot, ticket.generation).live);

  // A second copy of the same completion: freed already, so nobody owns it.
  // A reap path may never throw: it has healthy completions dequeued
  // alongside this one.
  LandingRing::Reaped duplicate{};
  EXPECT_NO_THROW(duplicate = ring.complete(ticket.slot, ticket.generation));
  EXPECT_FALSE(duplicate.live);

  // A generation that never existed, and a slot outside the plane.
  EXPECT_FALSE(ring.complete(ticket.slot, ticket.generation + 12345).live);
  EXPECT_FALSE(ring.complete(static_cast<std::uint16_t>(ring.slots() + 5), 1).live);

  // Releasing something the ring did not recognise is inert.
  EXPECT_NO_THROW(ring.release(duplicate));
}

TEST(LandingRing, RingsAreIndependentAcrossTargetsAndSelf) {
  LandingRing ring = make_ring();
  const auto peer = ring.acquire(0, WorkRequestID::ATOMIC_READ);
  const auto other = ring.acquire(5, WorkRequestID::ATOMIC_CAS);
  const auto self = ring.acquire(BaseContext::SELF_TARGET, WorkRequestID::WRITE_1S);
  EXPECT_NE(peer.slot, other.slot);
  EXPECT_NE(peer.slot, self.slot);
  EXPECT_NE(other.slot, self.slot);
  EXPECT_EQ(self.slot / BaseContext::ATOMIC_SLOTS_PER_TARGET, BaseContext::SELF_TARGET);
  EXPECT_LT(self.slot, BaseContext::ATOMIC_SCRATCH_WORDS);

  // Completing one leaves the others alone, kind and target included.
  const auto reaped = ring.complete(self.slot, self.generation);
  EXPECT_TRUE(reaped.live);
  EXPECT_EQ(reaped.kind, WorkRequestID::WRITE_1S);
  EXPECT_EQ(reaped.target, BaseContext::SELF_TARGET);
  EXPECT_TRUE(ring.in_flight(peer.slot));
  EXPECT_TRUE(ring.in_flight(other.slot));
  EXPECT_EQ(ring.in_flight_for(BaseContext::SELF_TARGET), 0U);
}

TEST(LandingRing, InspectDoesNotFreeTheSlot) {
  // The send-CQ drain identifies a completion and hands the landing word to
  // the completion handler. Only then does it free the slot, so a handler that
  // posts cannot be given the very slot it is reading.
  LandingRing ring = make_ring();
  const auto ticket = ring.acquire(6, WorkRequestID::ATOMIC_READ);

  const auto reaped = ring.inspect(ticket.slot, ticket.generation);
  EXPECT_TRUE(reaped.live);
  EXPECT_TRUE(ring.in_flight(ticket.slot));

  ring.release(reaped);
  EXPECT_FALSE(ring.in_flight(ticket.slot));
}

TEST(LandingRing, AcquireRejectsATargetItHasNoRingFor) {
  LandingRing ring = make_ring();
  EXPECT_THROW((void) ring.acquire(ring.targets(), WorkRequestID::ATOMIC_READ), LogicError);
}

TEST(WorkRequestId, OneSidedPackUnpackRoundTripCarriesTheGeneration) {
  const WorkRequestID id(WorkRequestID::ATOMIC_CAS, 251, 0xDEAD'BEEF);
  const WorkRequestID decoded{static_cast<std::uint64_t>(id)};
  EXPECT_EQ(decoded.type(), WorkRequestID::ATOMIC_CAS);
  EXPECT_EQ(decoded.queue_index(), 251U);
  EXPECT_EQ(decoded.generation(), 0xDEAD'BEEFU);
}

TEST(WorkRequestId, TwoSidedIdsCarryGenerationZero) {
  // A two-sided request has no landing slot, so its generation is 0. The ring
  // never issues 0, which keeps the two spaces from colliding.
  for (const auto type : {WorkRequestID::SEND, WorkRequestID::RECEIVE, WorkRequestID::RETX, WorkRequestID::READ}) {
    const WorkRequestID id(type, 4095);
    const WorkRequestID decoded{static_cast<std::uint64_t>(id)};

    EXPECT_EQ(decoded.type(), type);
    EXPECT_EQ(decoded.queue_index(), 4095U);
    EXPECT_EQ(decoded.generation(), 0U);
  }
}

TEST(WorkRequestId, EveryFieldIsIndependent) {
  // Extremes in every field at once: a packing bug that overlapped two of them
  // would corrupt at least one here.
  const WorkRequestID id(WorkRequestID::WRITE_1S, 0xFFFF, 0xFFFF'FFFF);
  const WorkRequestID decoded{static_cast<std::uint64_t>(id)};
  EXPECT_EQ(decoded.type(), WorkRequestID::WRITE_1S);
  EXPECT_EQ(decoded.queue_index(), 0xFFFFU);
  EXPECT_EQ(decoded.generation(), 0xFFFF'FFFFU);
}
