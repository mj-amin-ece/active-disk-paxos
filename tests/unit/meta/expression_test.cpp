// Pure-logic gtests for the Condition/Update DSL expansion (no Commpass::init, no XDP). The class meta::Expression
// turns member pointers into fixed-offset eBPF C dereferences at registration time, so the emitted strings are
// checkable without loading anything into the kernel.
//
// The per-slot cases mirror the xdp plane of examples/fd.cpp, which selects the state member pointer at run time
// from an array (one receive_kernel per monitored peer). The transform must compute the right offset from a member
// pointer that is a run-time value, not a literal `&Class::field`.

#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/payload_tag.h"
#include "meta/state.h"
#include "meta/update.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <typeindex>
#include <vector>

namespace {

struct Payload {
  std::uint8_t type;
  std::uint32_t node_index;
  std::uint64_t counter;
};

struct SlottedState : commpass::State {
  std::uint64_t heartbeat0{0};
  std::uint64_t heartbeat1{0};
  std::uint64_t heartbeat2{0};
};

constexpr std::array<std::uint64_t SlottedState::*, 3> HEARTBEAT_SLOT = {
    &SlottedState::heartbeat0, &SlottedState::heartbeat1, &SlottedState::heartbeat2};

}  // namespace

TEST(MetaExpression, PacketFieldExpandsToPacketBaseWithOffsetAndWidth) {
  const commpass::meta::Condition condition("{} == 3", &Payload::node_index);
  EXPECT_EQ(condition.to_string(),
            "(*(__u32 *) ((packet) + " + std::to_string(offsetof(Payload, node_index)) + ")) == 3");
}

TEST(MetaExpression, StateFieldExpandsToStateBase) {
  const commpass::meta::Update update("{} = 7", &SlottedState::heartbeat0);
  EXPECT_EQ(update.to_string(),
            "(*(__u64 *) ((state) + " + std::to_string(offsetof(SlottedState, heartbeat0)) + ")) = 7");
}

TEST(MetaExpression, RuntimeSelectedMemberPointerGetsPerSlotOffset) {
  // The slot is picked by a run-time index, as in examples/fd.cpp.
  for (std::size_t slot = 0; slot < HEARTBEAT_SLOT.size(); ++slot) {
    const commpass::meta::Update update("{} = {}", HEARTBEAT_SLOT[slot], &Payload::counter);
    const std::string expected = "(*(__u64 *) ((state) + "
        + std::to_string(offsetof(SlottedState, heartbeat0) + (slot * sizeof(std::uint64_t)))
        + ")) = (*(__u64 *) ((packet) + " + std::to_string(offsetof(Payload, counter)) + "))";
    EXPECT_EQ(update.to_string(), expected) << "slot " << slot;
  }
}

TEST(MetaExpression, UpdatesJoinInRegistrationOrder) {
  const std::string joined = commpass::meta::Updates({commpass::meta::Update("{} = 1", &SlottedState::heartbeat0),
                                                      commpass::meta::Update("{} = 2", &SlottedState::heartbeat1)})
                                 .to_string();

  const auto first = joined.find("+ " + std::to_string(offsetof(SlottedState, heartbeat0)) + ")) = 1");
  const auto second = joined.find("+ " + std::to_string(offsetof(SlottedState, heartbeat1)) + ")) = 2");
  ASSERT_NE(first, std::string::npos);
  ASSERT_NE(second, std::string::npos);
  EXPECT_LT(first, second);
}

// Updates owns its updates. A std::initializer_list member would not: its backing array dies at the end of the
// full expression, so a named Updates would read freed memory.
TEST(MetaExpression, AStoredUpdatesReadsBackLater) {
  const commpass::meta::Updates stored({commpass::meta::Update("{} = 1", &SlottedState::heartbeat0),
                                        commpass::meta::Update("{} = 2", &SlottedState::heartbeat1)});
  const std::vector<int> churn(4096, 7);  // reuse whatever the temporary array sat on
  EXPECT_EQ(stored.to_string(),
            commpass::meta::Updates({commpass::meta::Update("{} = 1", &SlottedState::heartbeat0),
                                     commpass::meta::Update("{} = 2", &SlottedState::heartbeat1)})
                .to_string());
  EXPECT_EQ(churn.size(), 4096U);
}

TEST(MetaExpression, OffsetOfIsTheRealOffset) {
  EXPECT_EQ(commpass::utils::offset_of(&SlottedState::heartbeat1), offsetof(SlottedState, heartbeat1));
  EXPECT_EQ(commpass::utils::offset_of(&SlottedState::heartbeat0), offsetof(SlottedState, heartbeat0));
}

// An expression knows the one state type its member pointers name, so the facade can offload that state when a
// kernel-side routine is registered. Updates that name two states throw `LogicError` (`bad-argument`).
namespace {
struct OtherState : commpass::State {
  std::uint32_t field{0};
};
}  // namespace

TEST(MetaExpression, AnExpressionKnowsTheStateTypeItReads) {
  EXPECT_EQ(commpass::meta::Expression("{} == {}", &Payload::node_index, &SlottedState::heartbeat0).state_type(),
            std::optional<std::type_index>{typeid(SlottedState)});
  EXPECT_EQ(commpass::meta::Expression("{} == 1", &Payload::node_index).state_type(), std::nullopt);
  EXPECT_EQ(commpass::meta::Condition::none().state_type(), std::nullopt);
  EXPECT_EQ(commpass::meta::Update("{} = 1", &OtherState::field).state_type(),
            std::optional<std::type_index>{typeid(OtherState)});
}

TEST(MetaExpression, UpdatesNamingOneStateReportItAndNoneReportNothing) {
  const commpass::meta::Updates one({commpass::meta::Update("{} = 1", &SlottedState::heartbeat0),
                                     commpass::meta::Update("{} = 2", &SlottedState::heartbeat1)});
  EXPECT_EQ(one.state_type(), std::optional<std::type_index>{typeid(SlottedState)});

  const commpass::meta::Updates none({commpass::meta::Update("{} = 1", &Payload::counter)});
  EXPECT_EQ(none.state_type(), std::nullopt);
  EXPECT_EQ(commpass::meta::Updates({}).state_type(), std::nullopt);
}

TEST(MetaExpression, UpdatesNamingTwoStatesAreRefusedByCode) {
  const commpass::meta::Updates updates({commpass::meta::Update("{} = 1", &SlottedState::heartbeat0),
                                         commpass::meta::Update("{} = 2", &OtherState::field)});

  try {
    (void) updates.state_type();
    FAIL() << "two states in one routine";
  } catch (const commpass::LogicError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::BAD_ARGUMENT);
  }
}

// An expression records the members it names. Before any program is generated, `validate` throws `ConfigError`
// (`dsl-field`) for a member of another type than the routine's payload, and for one past the payload or the state.
namespace {
struct Probe {
  std::uint32_t wide;
  std::uint16_t narrow;
};

struct Counters : commpass::State {
  std::uint64_t hits{0};
};

struct Other {
  std::uint32_t field;
};
}  // namespace

TEST(Expression, RecordsItsFields) {
  const commpass::meta::Condition condition("{} == {}", &Probe::wide, &Counters::hits);
  ASSERT_EQ(condition.fields().size(), 2U);
  EXPECT_EQ(condition.fields()[0].offset, offsetof(Probe, wide));
  EXPECT_EQ(condition.fields()[0].bytes, sizeof(std::uint32_t));
  EXPECT_EQ(condition.fields()[0].type_tag, commpass::meta::tag_of<Probe>());
  EXPECT_FALSE(condition.fields()[0].state);
  EXPECT_TRUE(condition.fields()[1].state);
}

TEST(Expression, AFieldOfAnotherTypeIsRefusedByCode) {
  const commpass::meta::Condition condition("{} == 1", &Other::field);
  try {
    condition.validate(commpass::meta::tag_of<Probe>(), sizeof(Probe), sizeof(Counters));
    FAIL() << "a member of another type";
  } catch (const commpass::ConfigError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::DSL_FIELD);
  }
}

TEST(Expression, AFieldPastTheStateIsRefusedByCode) {
  const commpass::meta::Condition condition("{} == 1", &Counters::hits);
  try {
    condition.validate(commpass::meta::tag_of<Probe>(), sizeof(Probe), 1);
    FAIL() << "a state member past the state";
  } catch (const commpass::ConfigError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::DSL_FIELD);
  }
}

TEST(Expression, AValidExpressionPasses) {
  const commpass::meta::Condition condition("{} == {}", &Probe::wide, &Counters::hits);
  EXPECT_NO_THROW(condition.validate(commpass::meta::tag_of<Probe>(), sizeof(Probe), sizeof(Counters)));
}

namespace {
struct NamesPacketPayload {
  int field;
};

struct NamesPacketState : commpass::State {
  int field{};
};
}  // namespace

// The timer callback of a kernel-side timeout has no packet, so its expiry updates may name state fields alone.
// The question is asked of the fields the updates recorded, not of their text: a literal "(packet)" in an update's
// constant text names no packet field.
TEST(Updates, NamesPacketReadsTheFieldsNotTheText) {
  EXPECT_TRUE(commpass::meta::Updates{commpass::U("{} = 1", &NamesPacketPayload::field)}.names_packet());
  EXPECT_FALSE(commpass::meta::Updates{commpass::U("{} = 1", &NamesPacketState::field)}.names_packet());
  EXPECT_TRUE(commpass::meta::Updates{commpass::U("{} = {}", &NamesPacketState::field, &NamesPacketPayload::field)}
                  .names_packet());
  EXPECT_FALSE(commpass::meta::Updates{commpass::U("{} = 1 /* (packet) */", &NamesPacketState::field)}.names_packet());
}

// A scalar argument may be a named value, not only a literal: a constant of the program, a local, a string held in a
// variable. The constructor must accept the argument as the caller holds it, by reference too.
TEST(MetaExpression, ANamedScalarIsAnArgumentLikeALiteral) {
  static constexpr int EXPECTED_INDEX = 7;
  const std::uint32_t local_mark = 42;
  const std::string suffix = "U";
  EXPECT_EQ(commpass::meta::Expression("{} == {}", &Payload::node_index, EXPECTED_INDEX).to_string(),
            commpass::meta::Expression("{} == {}", &Payload::node_index, 7).to_string());
  EXPECT_EQ(commpass::meta::Expression("{} == {}{}", &Payload::node_index, local_mark, suffix).to_string(),
            commpass::meta::Expression("{} == {}{}", &Payload::node_index, 42U, std::string("U")).to_string());
}
