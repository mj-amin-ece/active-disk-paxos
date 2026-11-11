// The AF_XDP redirect as an embedded program. The object compiled at build time from src/xdp/socket_redirect.c names
// its entry, its XSK map and the port word of its read-only data. The XSK map has 64 entries, keyed by the receive
// queue. The constructor sets the port word before the load. The frame header's magic, version and size are one
// plain-C definition the header and the programs share.
#include "net/header/frame_header.h"
#include "net/header/frame_wire.h"
#include "xdp/programs/subprogs/socket_redirect.h"
#include "xdp_access.h"

#include <bpf/libbpf.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <linux/bpf.h>

using commpass::xdp::SocketRedirect;
namespace net = commpass::net;

TEST(SocketRedirectElf, TheEmbeddedObjectNamesItsEntryTheQueueMapAndThePortWord) {
  const auto elf = SocketRedirect::embedded_object();
  ASSERT_GT(elf.size(), 0U);
  struct bpf_object *object = bpf_object__open_mem(elf.data(), elf.size(), nullptr);
  ASSERT_NE(object, nullptr) << "the embedded object does not open";
  EXPECT_NE(bpf_object__find_program_by_name(object, "redirect"), nullptr) << "the entry";

  struct bpf_map *xsk = bpf_object__find_map_by_name(object, "xsk_map");
  ASSERT_NE(xsk, nullptr) << "the XSK map is the object's";
  EXPECT_EQ(bpf_map__type(xsk), BPF_MAP_TYPE_XSKMAP);
  EXPECT_EQ(bpf_map__max_entries(xsk), static_cast<unsigned>(SocketRedirect::MAX_QUEUES))
      << "one entry per queue a NIC can have";

  struct bpf_map *rodata = bpf_object__find_map_by_name(object, ".rodata");
  ASSERT_NE(rodata, nullptr) << "the port lives in the read-only data";
  EXPECT_EQ(bpf_map__value_size(rodata), sizeof(std::uint16_t)) << "the port word alone";

  bpf_object__close(object);
}

TEST(SocketRedirectElf, ThePortIsSetBeforeTheLoad) {
  const SocketRedirect program(13254);  // opens the object and sets the word; nothing is loaded without a dispatcher
  std::size_t size = 0;
  const auto *bytes =
      static_cast<const std::uint8_t *>(bpf_map__initial_value(test_support::XdpAccess::rodata(program), &size));
  ASSERT_NE(bytes, nullptr);
  ASSERT_EQ(size, sizeof(std::uint16_t));

  std::uint16_t port = 0;
  std::memcpy(&port, bytes, sizeof port);
  EXPECT_EQ(port, 13254) << "the word is the instance's port, in host order as the program compares it";
}

TEST(FrameWire, TheHeaderAndTheProgramsShareOneDefinition) {
  EXPECT_EQ(net::FrameHeader::size, COMMPASS_FRAME_HDR);
  EXPECT_EQ(net::FrameHeader::MAGIC, COMMPASS_FRAME_MAGIC);
  EXPECT_EQ(net::FrameHeader::VERSION, COMMPASS_FRAME_VERSION);
}
