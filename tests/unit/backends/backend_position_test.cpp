#include "backends/backend.h"
#include "backends/remote_memory.h"
#include "net/header/frame_header.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <stdexcept>

using namespace commpass;

namespace {
/** A backend at position 1 of a three-position cluster that counts what reaches the backend, with a remote memory of
 * one slot (its passive write counts as a transmit). */
class CountingBackend : public backends::Backend, public backends::RemoteMemory {
 public:
  int created{0};
  int transmitted{0};

  CountingBackend() : backends::Backend(net::Position{1}, 3) {}

  net::Packet<mem::ViewBuffer> create_packet(std::size_t length) override { return make(length); }

  net::Packet<mem::ViewBuffer> create_packet(net::Position /*peer*/, std::size_t length) override {
    return make(length);
  }

  bool transmit(net::Position /*peer*/, net::Packet<mem::ViewBuffer> & /*packet*/) override {
    ++transmitted;
    return true;
  }

  bool transmit_broadcast(net::Packet<mem::ViewBuffer> & /*packet*/) override {
    ++transmitted;
    return true;
  }

  std::size_t poll(std::size_t /*max*/, backends::FrameSink & /*sink*/) override { return 0; }

  void release_slot(std::size_t /*slot*/) noexcept override {}

  [[nodiscard]] int readiness_fd() const noexcept override { return -1; }

  [[nodiscard]] backends::RemoteMemory *remote_memory() noexcept override { return this; }

  [[nodiscard]] std::size_t slots() const noexcept override { return 1; }

  [[nodiscard]] mem::ViewBuffer buffer(std::size_t /*slot*/) const override {
    return mem::ViewBuffer(m_landing.data(), m_landing.size());
  }

  void write(net::Position /*peer*/, std::size_t /*slot*/, net::Packet<mem::ViewBuffer> & /*packet*/) override {
    ++transmitted;
  }

  void read(net::Position /*peer*/, std::size_t /*remote_slot*/, std::size_t /*local_slot*/,
            std::size_t /*length*/) override {}

 protected:
  net::Packet<mem::ViewBuffer> packet_for(net::Position peer, std::size_t length) override {
    require_peer(peer);  // before the slot is taken
    return make(length);
  }

 private:
  mutable std::array<std::uint8_t, 8> m_landing{};  // `buffer` is const and hands out a writable view
  std::array<std::uint8_t, 256> m_scratch{};

  net::Packet<mem::ViewBuffer> make(std::size_t length) {
    ++created;
    net::Packet<mem::ViewBuffer> packet(mem::ViewBuffer(m_scratch.data(), net::FrameHeader::size + length),
                                        net::FrameHeader::size);
    net::frame_header(packet) = net::FrameHeader{};
    return packet;
  }
};
}  // namespace

// A `net::Position` can name this node or a position the cluster does not have. A send to either throws
// `LogicError` (`unknown-position`) before any slot is taken or anything reaches the backend. The RDMA queue-pair
// table has no pair at self and ends at the cluster's size, and a UDP send slot taken for a refused send would never
// be given back.
TEST(BackendPosition, ASendToSelfOrPastTheClusterIsRefusedBeforeASlotIsTaken) {
  CountingBackend backend;
  std::uint64_t value = 7;
  EXPECT_THROW(backend.send(net::Position{1}, value), commpass::LogicError) << "self";
  EXPECT_THROW(backend.send(net::Position{3}, value), commpass::LogicError) << "past the cluster";
  EXPECT_THROW(backend.send(net::Position{}, value), commpass::LogicError) << "unknown";
  EXPECT_EQ(backend.created, 0) << "no slot may be taken for a refused send";
  EXPECT_EQ(backend.transmitted, 0);

  EXPECT_NO_THROW(backend.send(net::Position{0}, value));
  EXPECT_NO_THROW(backend.send(net::Position{2}, value));
  EXPECT_EQ(backend.transmitted, 2);

  auto packet = backend.create_packet(8);
  EXPECT_THROW(backend.send(net::Position{1}, packet), commpass::LogicError) << "the raw form too";
  EXPECT_THROW(backend.remote_memory()->write(net::Position{1}, 0, value), commpass::LogicError)
      << "and the passive write";
  EXPECT_EQ(backend.created, 3) << "no slot for the refused passive write";

  EXPECT_NO_THROW(backend.remote_memory()->write(net::Position{0}, 0, value));
  EXPECT_EQ(backend.transmitted, 3);
}
