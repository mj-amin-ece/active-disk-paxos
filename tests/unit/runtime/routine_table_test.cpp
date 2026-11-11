#include "frames.h"
#include "meta/payload_tag.h"
#include "net/frame.h"
#include "net/header/frame_header.h"
#include "probe_backend.h"
#include "runtime/actions/routine_table.h"
#include "utils/error.h"

#include <array>
#include <cstring>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <vector>

using namespace commpass;

namespace {
struct A {
  std::uint64_t value;
};

struct B {
  std::uint64_t value;
};  // the same size as A: a B must still not reach A's routines

struct Clash {
  std::uint32_t value;
};

struct Wide {
  std::array<std::uint8_t, 64> bytes;
};
}  // namespace

// A forced collision of two tags: registration must refuse it.
template<>
struct commpass::meta::payload_tag<Clash> {
  static constexpr std::uint16_t value = commpass::meta::payload_tag<A>::value;
};

namespace {
template<typename T>
net::Frame<> frame_of(std::array<std::uint8_t, 8 + sizeof(T)> &bytes, net::Position from, const T &body) {
  net::FrameHeader header;
  header.set_tag(meta::tag_of<T>()).set_sender(from).set_length(sizeof(T));
  std::memcpy(bytes.data(), &header, 8);
  std::memcpy(bytes.data() + 8, &body, sizeof(T));
  return net::Frame<>(from, net::Packet<mem::ViewBuffer>(mem::ViewBuffer(bytes.data(), bytes.size()), 8));
}
}  // namespace

// A frame reaches the routines of its type only, after one length check,
// whatever other types of the same size are registered.
TEST(RoutineTable, AFrameReachesOnlyTheRoutinesOfItsTag) {
  RoutineTable table;
  int a_seen = 0;
  int b_seen = 0;
  table.register_receive<A>([](net::Position, const A &) { return true; }, [&](net::Position, A &) { ++a_seen; });
  table.register_receive<B>([](net::Position, const B &) { return true; }, [&](net::Position, B &) { ++b_seen; });

  std::array<std::uint8_t, 16> bytes{};
  auto frame = frame_of(bytes, net::Position{1}, A{42});
  table.execute(frame);
  EXPECT_EQ(a_seen, 1);
  EXPECT_EQ(b_seen, 0);
}

// The table remembers the last tag's bucket. Frames of two types in turn must
// still each reach their own routines, and a frame of an unknown tag between
// them must not disturb the memory.
TEST(RoutineTable, FramesOfTwoTagsInTurnReachTheirOwnRoutines) {
  RoutineTable table;
  int a_seen = 0;
  int b_seen = 0;
  table.register_receive<A>(std::true_type{}, [&](net::Position, A &) { ++a_seen; });
  table.register_receive<B>(std::true_type{}, [&](net::Position, B &) { ++b_seen; });

  std::array<std::uint8_t, 16> bytes{};
  std::array<std::uint8_t, 256> scratch{};
  for (int round = 0; round < 3; ++round) {
    auto frame_a = frame_of(bytes, net::Position{1}, A{1});
    table.execute(frame_a);
    auto frame_b = frame_of(bytes, net::Position{1}, B{2});
    table.execute(frame_b);
    auto unknown = test_support::frame_of<Wide>(scratch, sizeof(Wide));
    table.execute(unknown);
    auto frame_b_again = frame_of(bytes, net::Position{1}, B{3});
    table.execute(frame_b_again);
  }

  EXPECT_EQ(a_seen, 3);
  EXPECT_EQ(b_seen, 6);
  EXPECT_EQ(table.dropped_unknown_tag(), 3U);
}

TEST(RoutineTable, AFrameWithoutARoutineIsDroppedAndCounted) {
  RoutineTable table;
  table.register_receive<A>([](net::Position, const A &) { return true; }, [](net::Position, A &) {});
  std::array<std::uint8_t, 16> bytes{};
  auto frame = frame_of(bytes, net::Position{1}, B{1});
  table.execute(frame);
  EXPECT_EQ(table.dropped_unknown_tag(), 1U);
}

TEST(RoutineTable, AShortFrameOfTheRightTagDoesNotRunTheRoutine) {
  RoutineTable table;
  int seen = 0;
  table.register_receive<A>([](net::Position, const A &) { return true; }, [&](net::Position, A &) { ++seen; });

  std::array<std::uint8_t, 8 + 4> bytes{};  // four body bytes, A needs eight
  net::FrameHeader header;
  header.set_tag(meta::tag_of<A>()).set_sender(net::Position{1}).set_length(4);
  std::memcpy(bytes.data(), &header, 8);
  net::Frame<> frame(net::Position{1}, net::Packet<mem::ViewBuffer>(mem::ViewBuffer(bytes.data(), bytes.size()), 8));

  table.execute(frame);
  EXPECT_EQ(seen, 0);
}

// The length gate belongs to the bucket: it runs once per frame, before any routine's callable.
TEST(RoutineTable, AShortFrameIsGatedOncePerBucket) {
  RoutineTable table;
  int conditions = 0;
  int updates = 0;
  table.register_receive<Wide>(
      [&](net::Position, const Wide &) {
        ++conditions;
        return true;
      },
      [&](net::Position, Wide &) { ++updates; });
  table.register_receive<Wide>(
      [&](net::Position, const Wide &) {
        ++conditions;
        return true;
      },
      [&](net::Position, Wide &) { ++updates; });

  std::array<std::uint8_t, 256> scratch{};
  auto short_frame = test_support::frame_of<Wide>(scratch, sizeof(Wide) - 1);
  table.execute(short_frame);
  EXPECT_EQ(conditions, 0);
  EXPECT_EQ(updates, 0);
  EXPECT_EQ(table.dropped_short(), 1U);

  auto full = test_support::frame_of<Wide>(scratch, sizeof(Wide));
  table.execute(full);
  EXPECT_EQ(conditions, 2);
  EXPECT_EQ(updates, 2);
}

TEST(RoutineTable, TwoTypesWithOneTagAreRefused) {
  RoutineTable table;
  table.register_receive<A>([](net::Position, const A &) { return true; }, [](net::Position, A &) {});

  try {
    table.register_receive<Clash>([](net::Position, const Clash &) { return true; }, [](net::Position, Clash &) {});
    FAIL() << "two payload types with one tag must be refused";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::PAYLOAD_TAG_COLLISION);
    EXPECT_NE(std::string(error.what()).find("Clash"), std::string::npos) << error.what();
  }

  // the same type again is fine: two routines on one type share the bucket
  EXPECT_NO_THROW(table.register_receive<A>([](net::Position, const A &) { return false; }, [](net::Position, A &) {}));
}

// The kernel-side registrations claim their tag in the same table. A collision across the two sides throws
// `ConfigError` (`payload-tag-collision`), as one within user space does.
TEST(RoutineTable, AClaimedTagCollidesLikeARegisteredOne) {
  RoutineTable table;
  table.register_receive<A>([](net::Position, const A &) { return true; }, [](net::Position, A &) {});
  EXPECT_NO_THROW(table.claim(meta::tag_of<A>(), meta::type_name<A>())) << "the same type claims its own tag";

  try {
    table.claim(meta::tag_of<Clash>(), meta::type_name<Clash>());
    FAIL() << "another type's claim of A's tag must be refused";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::PAYLOAD_TAG_COLLISION);
  }

  RoutineTable other;
  other.claim(meta::tag_of<A>(), meta::type_name<A>());
  EXPECT_THROW(
      other.register_receive<Clash>([](net::Position, const Clash &) { return true; }, [](net::Position, Clash &) {}),
      ConfigError)
      << "a claim holds the tag for its type";
}

// The table remembers the last tag's bucket, and a routine registered after
// that frame goes into the same bucket: the map's nodes never move, the vector
// grows. The next frame of the tag must reach the new routine too.
TEST(RoutineTable, ARoutineRegisteredAfterTheFirstFrameIsReachedByTheNextOne) {
  RoutineTable table;
  int first_seen = 0;
  int second_seen = 0;
  table.register_receive<A>([](net::Position, const A &) { return true; }, [&](net::Position, A &) { ++first_seen; });

  std::array<std::uint8_t, 16> bytes{};
  auto frame = frame_of(bytes, net::Position{1}, A{1});
  table.execute(frame);  // the cache now points at A's bucket

  table.register_receive<A>([](net::Position, const A &) { return true; }, [&](net::Position, A &) { ++second_seen; });
  table.execute(frame);
  EXPECT_EQ(first_seen, 2);
  EXPECT_EQ(second_seen, 1) << "the routine registered after the cache warmed is reached through it";
}

namespace {
// A slot owner that records the slots released to it.
class RecordingOwner : public net::SlotOwner {
 public:
  std::vector<std::size_t> released;

  void release(std::size_t slot) noexcept override { released.push_back(slot); }
};

// A frame of `body` that sits in `slot` of `owner`, so a routine may take it.
template<typename T>
net::Frame<> owned_frame_of(std::array<std::uint8_t, 8 + sizeof(T)> &bytes, net::Position from, const T &body,
                            net::SlotOwner &owner, std::size_t slot) {
  net::FrameHeader header;
  header.set_tag(meta::tag_of<T>()).set_sender(from).set_length(sizeof(T));
  std::memcpy(bytes.data(), &header, 8);
  std::memcpy(bytes.data() + 8, &body, sizeof(T));
  net::Packet<mem::ViewBuffer> packet(mem::ViewBuffer(bytes.data(), bytes.size()), 8);
  return net::Frame<>(from, packet, owner, slot);
}
}  // namespace

// An update may declare the frame as its third parameter and gets the frame the payload rode in on. The
// two-parameter form keeps working beside it.
TEST(RoutineTable, AThreeParameterUpdateReceivesTheFrame) {
  RoutineTable table;
  int two = 0;
  int three = 0;
  net::Position seen_sender{};
  std::uint16_t seen_tag = 0;
  std::uint64_t seen_value = 0;

  table.register_receive<A>([](net::Position, const A &) { return true; }, [&](net::Position, A &) { ++two; });
  table.register_receive<A>([](net::Position, const A &) { return true; },
                            [&](net::Position, A &payload, net::Frame<> &frame) {
                              ++three;
                              seen_sender = frame.sender();
                              seen_tag = frame.tag();
                              seen_value = payload.value;
                            });

  std::array<std::uint8_t, 16> bytes{};
  auto frame = frame_of(bytes, net::Position{2}, A{77});
  table.execute(frame);
  EXPECT_EQ(two, 1);
  EXPECT_EQ(three, 1);
  EXPECT_EQ(seen_sender, net::Position{2});
  EXPECT_EQ(seen_tag, meta::tag_of<A>());
  EXPECT_EQ(seen_value, 77U);
}

// An ack re-sends the frames of its tag, and on AF_XDP the TX ring then owns
// the frame, so a receive on that tag cannot take them. On a tag without an
// ack the take succeeds.
TEST(RoutineTable, AFrameOfATagWithAnAckIsNotTakable) {
  RecordingOwner owner;
  register_test::ProbeBackend backend;
  RoutineTable with_ack;
  std::optional<ErrorCode> refused;
  std::optional<net::Held> held;

  with_ack.register_receive<A>([](net::Position, const A &) { return true; },
                               [&](net::Position, A &, net::Frame<> &frame) {
                                 EXPECT_FALSE(frame.takable());
                                 try {
                                   held.emplace(frame.take());
                                 } catch (const LogicError &error) {
                                   refused = error.code();
                                 }
                               });
  with_ack.register_ack<A>(backend, [](net::Position, const A &) { return true; }, [](net::Position, A &) {});

  std::array<std::uint8_t, 16> bytes{};
  auto frame = owned_frame_of(bytes, net::Position{1}, A{5}, owner, 9);
  with_ack.execute(frame);
  EXPECT_FALSE(held.has_value());
  ASSERT_TRUE(refused.has_value()) << "the take on an ack's tag was not refused";
  EXPECT_EQ(*refused, ErrorCode::FRAME_NOT_TAKABLE);
  EXPECT_EQ(backend.sends, 1U) << "the ack re-sent the frame";

  RoutineTable alone;
  alone.register_receive<A>([](net::Position, const A &) { return true; },
                            [&](net::Position, A &, net::Frame<> &frame) {
                              EXPECT_TRUE(frame.takable());
                              held.emplace(frame.take());
                            });

  std::array<std::uint8_t, 16> bytes2{};
  auto frame2 = owned_frame_of(bytes2, net::Position{1}, A{6}, owner, 4);
  alone.execute(frame2);
  ASSERT_TRUE(held.has_value());
  EXPECT_EQ(held->slot(), 4U);

  // Dropping the hold gives the slot back to its owner.
  held.reset();
  EXPECT_EQ(owner.released, (std::vector<std::size_t>{4}));
}
