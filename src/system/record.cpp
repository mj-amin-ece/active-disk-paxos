#include "system/record.h"

#include "net/wire.h"
#include "utils/constants.h"
#include "utils/error.h"
#include "utils/logger.h"
#include "utils/serializable.h"

#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <limits>
#include <stdexcept>

/*
 * The discovery record's bytes (layer 3, system): written and read through the serialisation helpers by the one
 * adapter that spells the layout out. The local record is built from the local system and the hooks; a remote is
 * built from a record and the hooks.
 */

namespace commpass::system {

namespace {
/**
 * The one type in the library that spells the record's bytes out. It derives from `BinarySerializable` because the
 * builder and the parser are protected members of it. A test pins the bytes: tests/unit/discovery/record_test.cpp.
 */
class Wire : public utils::BinarySerializable<DiscoveryRecord::SIZE> {
 private:
  /** A blob's header on the wire: the four id bytes and the length byte. */
  static constexpr std::size_t BLOB_HEADER = 5;

  /** The count byte that opens the area. */
  static constexpr std::size_t COUNT_BYTE = 1;
  const DiscoveryRecord &m_record;

 public:
  explicit Wire(const DiscoveryRecord &record) : m_record(record) {}

  /** Write the record's bytes into `out`: the common part, then the blobs' count and `[id(4)][length(1)][bytes]` per
   * blob; the rest zero. */
  void serialize(std::span<std::uint8_t, serialized_size> out) const {
    std::size_t area = COUNT_BYTE;
    for (const DiscoveryRecord::Blob &blob : m_record.blobs) {
      area += BLOB_HEADER + blob.bytes.size();
    }
    if (area > DiscoveryRecord::BLOB_AREA) {
      throw ConfigError(ErrorCode::PEER_RECORD,
                        fmt::format("DiscoveryRecord: the capability blobs exceed the {}-byte area ({} bytes)",
                                    DiscoveryRecord::BLOB_AREA, area));
    }
    if (m_record.blobs.size() > std::numeric_limits<std::uint8_t>::max()) {  // the count is one byte
      throw ConfigError(ErrorCode::PEER_RECORD, "DiscoveryRecord: more than 255 capability blobs");
    }

    // The common part by field, then the count of blobs. The bytes no field covers stay zero.
    std::ranges::fill(out, 0);
    BinaryBuilder builder(out);
    builder.add(m_record.version)
        .add(static_cast<std::uint8_t>(m_record.role))
        .add(m_record.port)
        .add(m_record.position.value)
        .add(m_record.mac.bytes())
        .add(m_record.ip.bytes())
        .add(m_record.xdp_support)
        .add(m_record.backends)
        .add(static_cast<std::uint8_t>(m_record.blobs.size()));

    for (const DiscoveryRecord::Blob &blob : m_record.blobs) {
      if (blob.bytes.size() > std::numeric_limits<std::uint8_t>::max()) {  // the length is one byte
        throw ConfigError(ErrorCode::PEER_RECORD, "DiscoveryRecord: a capability blob is longer than 255 bytes");
      }
      builder.add(blob.kind).add(static_cast<std::uint8_t>(blob.bytes.size())).add(blob.bytes);
    }
  }

  /** The record the bytes describe: the common part by field, then the blobs (\see parse_blobs). */
  static DiscoveryRecord parse(std::span<std::uint8_t, serialized_size> bytes) {
    BinaryParser parser(bytes);
    DiscoveryRecord record;
    record.version = parser.get<std::uint8_t>();
    if (record.version != net::OOB_VERSION) {
      throw ConfigError(
          ErrorCode::PEER_RECORD,
          fmt::format("DiscoveryRecord: version {}, this binary speaks {}", record.version, net::OOB_VERSION));
    }

    // A role byte naming no `Role` enumerator comes from a skewed or malformed peer. It is clamped to MEMBER and
    // logged, so the skew is visible.
    auto role_byte = parser.get<std::uint8_t>();
    if (role_byte > static_cast<std::uint8_t>(Role::CLIENT)) {
      Logger::get().debug("Discovery: unknown role byte {} clamped to MEMBER", role_byte);
      role_byte = static_cast<std::uint8_t>(Role::MEMBER);
    }
    record.role = static_cast<Role>(role_byte);

    // Port 0 names no process, since it is not a bindable UDP port: a peer that never recorded one, or a zeroed
    // record. It is clamped to the default and logged.
    record.port = parser.get<std::uint16_t>();
    if (record.port == 0) {
      Logger::get().debug("Discovery: record advertised port 0; clamping to default");
      record.port = constants::DEFAULT_PORT;
    }

    record.position = net::Position{parser.get<std::uint16_t>()};
    record.mac = parser.get<net::MacAddress, net::MacAddress::size>();
    record.ip = parser.get<net::IpAddress, net::IpAddress::size>();
    record.xdp_support = parser.get<XdpSupport>();
    record.backends = parser.get<std::uint8_t>();
    parse_blobs(bytes, record);
    return record;
  }

  /**
   * Parse the blob area into `record`: a count, then `[id(4)][length(1)][bytes]` per blob, the id big-endian.
   * \throws `ConfigError` (`peer-record`) when a blob's header or bytes run past the record.
   */
  static void parse_blobs(std::span<const std::uint8_t, serialized_size> bytes, DiscoveryRecord &record) {
    const std::size_t count = bytes[DiscoveryRecord::COMMON_SIZE];
    std::size_t offset = DiscoveryRecord::COMMON_SIZE + COUNT_BYTE;
    for (std::size_t i = 0; i < count; ++i) {
      if (offset + BLOB_HEADER > DiscoveryRecord::SIZE) {
        throw ConfigError(
            ErrorCode::PEER_RECORD,
            fmt::format("DiscoveryRecord: {} capability blobs announced, blob {} has no header", count, i));
      }

      const std::uint32_t id = net::wire::get_u32(bytes, offset);
      const std::size_t length = bytes[offset + 4];
      if (offset + BLOB_HEADER + length > DiscoveryRecord::SIZE) {
        throw ConfigError(ErrorCode::PEER_RECORD,
                          fmt::format("DiscoveryRecord: a capability blob of {} bytes runs past the record", length));
      }

      const auto first = bytes.begin() + static_cast<std::ptrdiff_t>(offset + BLOB_HEADER);
      record.blobs.push_back(
          {.kind = id, .bytes = std::vector<std::uint8_t>(first, first + static_cast<std::ptrdiff_t>(length))});
      offset += BLOB_HEADER + length;
    }
  }
};
}  // namespace

DiscoveryRecord DiscoveryRecord::of(const LocalSystem &local, net::Position self,
                                    std::span<const CapabilityHook> hooks) {
  DiscoveryRecord record;
  record.version = net::OOB_VERSION;
  record.role = local.role();
  record.port = local.port();
  record.position = self;
  record.mac = local.interface().mac();
  record.ip = local.interface().default_ip();
  record.xdp_support = local.interface().xdp_support();

  // The backends byte: the two kernel bits (a kind's support is its probe over the record, not a bit).
  record.backends = static_cast<std::uint8_t>((local.is_xdp_supported() ? XDP_BIT : 0U)
                                              | (local.is_af_xdp_supported() ? AF_XDP_BIT : 0U));

  // One blob per backend whose hook writes one.
  for (const CapabilityHook &hook : hooks) {
    if (hook.write) {
      std::vector<std::uint8_t> bytes = hook.write(local);
      if (!bytes.empty()) {
        record.blobs.push_back({.kind = hook.kind, .bytes = std::move(bytes)});
      }
    }
  }
  return record;
}

void DiscoveryRecord::write(std::span<std::uint8_t, SIZE> out) const {
  Wire(*this).serialize(out);
}

DiscoveryRecord DiscoveryRecord::read(std::span<const std::uint8_t, SIZE> bytes) {
  std::array<std::uint8_t, SIZE> copy{};
  std::ranges::copy(bytes, copy.begin());
  return Wire::parse(copy);
}

RemoteSystem DiscoveryRecord::to_remote(std::span<const CapabilityHook> hooks) const {
  NetworkInterface interface = NetworkInterface::remote(mac, ip, xdp_support);
  RemoteSystem remote(std::move(interface), (backends & XDP_BIT) != 0, (backends & AF_XDP_BIT) != 0, role, port);
  for (const Blob &blob : blobs) {
    const auto hook = std::ranges::find_if(hooks, [&](const CapabilityHook &candidate) {
      return candidate.kind == blob.kind && candidate.parse != nullptr;
    });
    if (hook == hooks.end()) {
      Logger::get().debug(
          "Discovery: a record carries a capability blob for backend kind#{:08x}, which no backend here reads; skipped",
          blob.kind);
      continue;
    }
    hook->parse(remote, blob.bytes);
  }
  return remote;
}

}  // namespace commpass::system
