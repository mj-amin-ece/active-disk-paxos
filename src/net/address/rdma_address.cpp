#include "net/address/rdma_address.h"

#include "utils/error.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cstdint>
#include <type_traits>

/*
 * The conversions of the RDMA addresses and the wire form of the port (layer 2, net). A GID becomes IPv6 text
 * through the C library; the 20 bytes of a port are written and read through the serialisation helpers.
 */

namespace commpass::net {

GidAddress::GidAddress() = default;

GidAddress::GidAddress(std::span<const std::uint8_t, size> bytes) : Address(bytes) {}

GidAddress::GidAddress(const std::uint8_t *bytes) : Address(bytes) {}

GidAddress::GidAddress(const std::string &text) {
  struct in6_addr parsed{};
  if (inet_pton(AF_INET6, text.c_str(), &parsed) != 1) {
    throw ConfigError(ErrorCode::INVALID_ADDRESS, "Invalid address");
  }
  std::copy(parsed.s6_addr, parsed.s6_addr + size, m_bytes.begin());
}

std::string GidAddress::to_string() const noexcept {
  struct in6_addr address{};
  std::ranges::copy(m_bytes, address.s6_addr);
  char text[INET6_ADDRSTRLEN]{};
  inet_ntop(AF_INET6, &address, text, INET6_ADDRSTRLEN);
  return {text};
}

RdmaPort::RdmaPort(int port_index, std::optional<GidAddress> gid, LidAddress lid, std::uint8_t gid_index)
    : m_port_index(static_cast<std::uint8_t>(port_index)), m_lid(lid), m_gid(gid), m_gid_index(gid_index) {}

int RdmaPort::port_index() const noexcept {
  return m_port_index;
}

const std::optional<GidAddress> &RdmaPort::gid() const noexcept {
  return m_gid;
}

LidAddress RdmaPort::lid() const noexcept {
  return m_lid;
}

std::uint8_t RdmaPort::gid_index() const noexcept {
  return m_gid_index;
}

std::string RdmaPort::to_string() const noexcept {
  std::string text = "Port " + std::to_string(m_port_index) + ":\n";
  if (m_gid) {
    text += "  GID: " + m_gid->to_string() + "\n";
  }
  text += "  LID: " + std::to_string(m_lid) + "\n";
  return text;
}

void RdmaPort::serialize(std::span<std::uint8_t, serialized_size> output) const {
  auto builder = BinaryBuilder(output).add(m_port_index).add(m_lid);
  if (m_gid) {
    builder.add(static_cast<std::uint8_t>(1)).add(m_gid->bytes());
  } else {
    builder.add(static_cast<std::uint8_t>(0));
  }
}

RdmaPort RdmaPort::deserialize(const std::span<std::uint8_t, serialized_size> &&data) {
  BinaryParser parser(data);
  const int port_index = parser.get<std::remove_cvref_t<decltype(m_port_index)>>();
  const auto lid = parser.get<LidAddress>();
  const bool has_gid = parser.get<std::uint8_t>() != 0;
  if (has_gid) {
    return {port_index, GidAddress(parser.get_span<GidAddress::size>()), lid};
  }
  return {port_index, std::nullopt, lid};
}

}  // namespace commpass::net
