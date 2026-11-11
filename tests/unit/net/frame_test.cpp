#include "mem/buffer.h"
#include "net/frame.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <utility>
#include <vector>

using namespace commpass;

// A received frame names its sender by position; nothing in net/ depends on system/.
TEST(Frame, CarriesTheSenderPositionAndTheBody) {
  struct Body {
    std::uint32_t first;
    std::uint32_t second;
  };

  std::array<std::uint8_t, 8 + sizeof(Body)> bytes{};
  const Body body{7, 9};
  std::memcpy(bytes.data() + 8, &body, sizeof(body));
  net::Packet<mem::ViewBuffer> packet(mem::ViewBuffer(bytes.data(), bytes.size()), 8);
  net::Frame<> frame(net::Position{3}, std::move(packet));

  EXPECT_EQ(frame.sender(), net::Position{3});
  EXPECT_EQ(frame.get<Body>().first, 7U);
  EXPECT_EQ(frame.get<Body>().second, 9U);
  EXPECT_EQ(frame.packet().header_bytes(), 8U);
}

// A typed read of a frame shorter than the headers plus the body throws `LogicError` (`out-of-range`). The routine
// table's length gate drops such a frame before any routine reads it.
TEST(Frame, ATypedReadPastTheBytesIsRefused) {
  struct Body {
    std::uint64_t words[4];
  };

  std::array<std::uint8_t, 8 + 8> bytes{};
  net::Packet<mem::ViewBuffer> packet(mem::ViewBuffer(bytes.data(), bytes.size()), 8);
  net::Frame<> frame(net::Position{0}, std::move(packet));
  EXPECT_THROW((void) frame.get<Body>(), commpass::LogicError);
}

// A frame owns its slot. A backend builds a frame with itself as the owner; a routine may take it, and the slot
// stays the holder's until the Held dies.
namespace {
struct Probe {
  std::uint32_t value;
};

class RecordingOwner : public net::SlotOwner {
 public:
  std::vector<std::size_t> released;

  void release(std::size_t slot) noexcept override { released.push_back(slot); }
};

struct Bytes {
  std::array<std::uint8_t, 8 + sizeof(Probe)> bytes{};

  net::Packet<mem::ViewBuffer> packet() {
    const Probe probe{42};
    std::memcpy(bytes.data() + 8, &probe, sizeof(probe));
    return net::Packet<mem::ViewBuffer>(mem::ViewBuffer(bytes.data(), bytes.size()), 8);
  }
};
}  // namespace

TEST(Frame, AFrameWithoutAnOwnerIsNotTakable) {
  Bytes storage;
  auto packet = storage.packet();
  net::Frame<> frame(net::Position{1}, packet);

  EXPECT_FALSE(frame.takable());
  try {
    (void) frame.take();
    FAIL() << "a frame nobody owns was taken";
  } catch (const LogicError &e) {
    EXPECT_EQ(e.code(), ErrorCode::FRAME_NOT_TAKABLE);
  }
}

TEST(Frame, ATakenFrameReleasesItsSlotWhenTheHeldDies) {
  RecordingOwner owner;
  Bytes storage;
  auto packet = storage.packet();
  net::Frame<> frame(net::Position{1}, packet, owner, 7);
  EXPECT_TRUE(frame.takable());
  EXPECT_FALSE(frame.taken());

  {
    const net::Held held = frame.take();
    EXPECT_TRUE(frame.taken());
    EXPECT_FALSE(frame.takable());
    EXPECT_EQ(held.slot(), 7U);
    EXPECT_TRUE(owner.released.empty()) << "released while held";
  }
  EXPECT_EQ(owner.released, (std::vector<std::size_t>{7}));
}

TEST(Frame, ATakeTwiceIsRefusedByName) {
  RecordingOwner owner;
  Bytes storage;
  auto packet = storage.packet();
  net::Frame<> frame(net::Position{1}, packet, owner, 3);
  const net::Held held = frame.take();

  try {
    (void) frame.take();
    FAIL() << "taken twice";
  } catch (const LogicError &e) {
    EXPECT_EQ(e.code(), ErrorCode::FRAME_TAKEN_TWICE);
  }
}

TEST(Frame, AForbiddenTakeIsRefusedByName) {
  RecordingOwner owner;
  Bytes storage;
  auto packet = storage.packet();
  net::Frame<> frame(net::Position{1}, packet, owner, 3);

  frame.forbid_take();  // the routine table's mark for a tag an ack re-sends
  EXPECT_FALSE(frame.takable());
  try {
    (void) frame.take();
    FAIL() << "a forbidden frame was taken";
  } catch (const LogicError &e) {
    EXPECT_EQ(e.code(), ErrorCode::FRAME_NOT_TAKABLE);
  }
  EXPECT_TRUE(owner.released.empty());
}

TEST(Held, AMovedFromHeldReleasesNothing) {
  RecordingOwner owner;
  Bytes storage;
  auto packet = storage.packet();
  net::Frame<> frame(net::Position{1}, packet, owner, 7);

  {
    net::Held first = frame.take();
    {
      const net::Held second = std::move(first);
      EXPECT_EQ(second.slot(), 7U);
    }
    EXPECT_EQ(owner.released, (std::vector<std::size_t>{7})) << "the moved-to Held released once";
  }
  EXPECT_EQ(owner.released, (std::vector<std::size_t>{7})) << "the moved-from Held released again";
}

TEST(Held, ItReadsTheFrameItTook) {
  RecordingOwner owner;
  Bytes storage;
  auto packet = storage.packet();
  net::Frame<> frame(net::Position{5}, packet, owner, 2);
  net::Held held = frame.take();

  EXPECT_EQ(held.sender(), net::Position{5});
  EXPECT_EQ(held.get<Probe>().value, 42U);
  EXPECT_EQ(held.packet().header_bytes(), 8U);
}
