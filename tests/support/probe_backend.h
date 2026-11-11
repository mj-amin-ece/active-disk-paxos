#pragma once

#include "backends/backend.h"
#include "meta/payload_tag.h"
#include "net/address/ip_address.h"
#include "net/address/mac_address.h"
#include "net/header/frame_header.h"
#include "peers.h"
#include "runtime/registers/message.h"
#include "system/system.h"
#include "utils/constants.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

/** Test doubles shared by the register engine suites: no NIC, no wire. */
namespace register_test {

using namespace commpass;

// A RemoteSystem without a NIC, built field by field by tests/support/peers.h, never by byte offset.
inline system::RemoteSystem make_remote(const net::IpAddress &address, const std::string &name,
                                        system::Role role = system::Role::MEMBER,
                                        std::uint16_t port = constants::DEFAULT_PORT) {
  return test_support::make_remote({.name = name, .ip = address.to_string(), .port = port, .role = role});
}

/**
 * A Backend that never touches a wire: it hands out one scratch packet and records what the engine sent through it.
 * `fail_next_create` makes the next packet allocation throw, which is how the ordering tests stop the engine exactly
 * between its install and its ack.
 */
class ProbeBackend : public backends::Backend {
 public:
  bool fail_next_create{false};
  std::size_t sends{0};

  /** The body of the last packet sent, after the frame header: what the engine wrote. */
  std::vector<std::uint8_t> last_sent;

  /** The frame header's tag of the last packet sent. */
  std::uint16_t last_tag{0};

  // No self and no bound: the register rigs send to every position of their hand-built clusters.
  ProbeBackend() : backends::Backend(net::Position{}, net::Position::UNKNOWN) {}

  /** Every unicast destination, in send order (a broadcast appends nothing). Ordering tests read it to see which
   * peer a rank addressed. */
  std::vector<net::Position> targets;

  net::Packet<mem::ViewBuffer> create_packet(std::size_t payload_length) override { return m_create(payload_length); }

  net::Packet<mem::ViewBuffer> create_packet(net::Position /*peer*/, std::size_t payload_length) override {
    return m_create(payload_length);
  }

  bool transmit(net::Position destination, net::Packet<mem::ViewBuffer> &packet) override {
    ++sends;
    targets.push_back(destination);
    record(packet);
    return true;
  }

  bool transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) override {
    ++sends;
    record(packet);
    return true;
  }

  std::size_t poll(std::size_t /*max*/, backends::FrameSink & /*sink*/) override {
    return 0;  // nothing ever arrives: this test drives the action chain by hand
  }

  void release_slot(std::size_t /*slot*/) noexcept override {}

  [[nodiscard]] int readiness_fd() const noexcept override { return -1; }

 private:
  std::array<std::uint8_t, 256 + net::FrameHeader::size> m_scratch{};

  void record(net::Packet<mem::ViewBuffer> &packet) {
    last_tag = net::frame_header(packet).tag();
    last_sent.assign(packet.buffer().data() + packet.header_bytes(), packet.buffer().data() + packet.size());
  }

  net::Packet<mem::ViewBuffer> m_create(std::size_t payload_length) {
    if (fail_next_create) {
      fail_next_create = false;
      throw std::runtime_error("ProbeBackend: packet allocation refused");
    }
    if (net::FrameHeader::size + payload_length > m_scratch.size()) {
      throw std::runtime_error("ProbeBackend payload exceeds the scratch buffer");
    }

    m_scratch.fill(0);
    mem::ViewBuffer buffer(m_scratch.data(), net::FrameHeader::size + payload_length);
    net::Packet<mem::ViewBuffer> packet(buffer, net::FrameHeader::size);
    net::frame_header(packet) = net::FrameHeader{};
    return packet;
  }
};

/** Lay a register message out in `wire`, behind a frame header carrying the engine's tag, and return it as a packet.
 * This is the wire image of a test; `net::Frame` is the library's. */
struct Wire {
  std::array<std::uint8_t, 64 + net::FrameHeader::size> wire{};
  std::size_t size{0};

  Wire(registers::MsgType type, std::uint16_t reg_id, std::uint64_t op_id, std::uint64_t detail,
       std::span<const std::uint8_t> value) {
    registers::RegisterHeader header{};  // the default carries the version
    if (net::FrameHeader::size + sizeof(header) + value.size() > wire.size()) {
      throw std::runtime_error("Wire value too large for the wire buffer");
    }

    header.type = type;
    header.reg_id = reg_id;
    header.value_bytes = static_cast<std::uint16_t>(value.size());
    header.op_id = op_id;
    header.detail = detail;

    net::FrameHeader frame;
    frame.set_tag(meta::tag_of<registers::RegisterHeader>())
        .set_length(static_cast<std::uint16_t>(sizeof(header) + value.size()));
    std::memcpy(wire.data(), &frame, net::FrameHeader::size);
    std::memcpy(wire.data() + net::FrameHeader::size, &header, sizeof(header));
    std::ranges::copy(value, wire.begin() + net::FrameHeader::size + sizeof(header));
    size = net::FrameHeader::size + sizeof(header) + value.size();
  }

  net::Packet<mem::ViewBuffer> packet() {
    mem::ViewBuffer buffer(wire.data(), size);
    return net::Packet<mem::ViewBuffer>(buffer, net::FrameHeader::size);
  }
};

inline registers::RegisterHeader header_of(const std::vector<std::uint8_t> &bytes) {
  registers::RegisterHeader out{};
  std::memcpy(&out, bytes.data(), sizeof(out));
  return out;
}

}  // namespace register_test
