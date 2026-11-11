#include "backends/afxdp/umem.h"

#include "utils/error.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>

/*
 * The UMEM's construction (layer 7, backends): the frame count validated, the region allocated page-aligned and
 * registered with the kernel together with its two rings, the pool of free frames filled. The sockets post their
 * shares of the receive half on their fill rings. Everything after construction is in the header.
 */

namespace commpass::backends::afxdp {
// The UMEM is page-aligned memory from `posix_memalign` and must go back through `free()`, so the OwnedBuffer gets
// that deallocator explicitly. Its default is `delete[]`, which would be an allocator mismatch.
Umem::Umem(std::uint32_t slot_count)
    : m_buffer(
          static_cast<std::size_t>(slot_count * DEFAULT_FRAME_SIZE),
          [](std::size_t size) { return allocate_buffer(static_cast<std::uint32_t>(size)); },
          [](void *memory) { std::free(memory); }),
      m_umem(nullptr, ::xsk_umem__delete), m_slot_count(slot_count) {
  // Ring sizes must be powers of two, and the sockets post half the pool on their fill rings, so a tiny or crooked
  // slot count would break the RX/TX split.
  if (slot_count < 2 * XSK_RING_PROD__DEFAULT_NUM_DESCS || (slot_count & (slot_count - 1)) != 0) {
    throw ConfigError(ErrorCode::INVALID_OPTION,
                      "UMEM slot count must be a power of two >= "
                          + std::to_string(2 * XSK_RING_PROD__DEFAULT_NUM_DESCS));
  }

  struct xsk_umem_config umem_config = {};
  umem_config.fill_size = slot_count;
  umem_config.comp_size = XSK_RING_CONS__DEFAULT_NUM_DESCS;
  umem_config.frame_size = DEFAULT_FRAME_SIZE;
  umem_config.frame_headroom = XSK_UMEM__DEFAULT_FRAME_HEADROOM;
  umem_config.flags = XSK_UMEM__DEFAULT_FLAGS;

  struct xsk_umem *umem = nullptr;

  // libbpf returns the negated errno (it does not set errno): the reason is -rc.
  const int rc = ::xsk_umem__create(&umem, static_cast<void *>(m_buffer.data()), m_buffer.size(), &m_fill_ring,
                                    &m_completion_ring, &umem_config);
  if (rc < 0 || umem == nullptr) {
    throw EnvironmentError(
        ErrorCode::XDP_SETUP,
        fmt::format("AF_XDP: xsk_umem__create failed: {}", rc < 0 ? std::strerror(-rc) : "no UMEM returned"));
  }

  m_umem.reset(umem);

  // Every frame starts free: the pool holds each frame's offset.
  m_free_frames.reserve(slot_count);
  for (std::size_t i = 0; i < slot_count; i++) {
    m_free_frames.push_back(i * DEFAULT_FRAME_SIZE);
  }
}

std::uint8_t *Umem::allocate_buffer(std::uint32_t bytes) {
  std::uint8_t *memory = nullptr;
  if (posix_memalign(reinterpret_cast<void **>(&memory), getpagesize(), bytes) != 0) {
    throw EnvironmentError(ErrorCode::ALLOCATION, "Failed to allocate buffer");
  }
  if ((reinterpret_cast<std::uintptr_t>(memory)) % getpagesize() != 0) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Buffer is not page aligned during creation");
  }
  return memory;
}
}  // namespace commpass::backends::afxdp
