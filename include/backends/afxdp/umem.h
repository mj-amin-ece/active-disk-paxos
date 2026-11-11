#pragma once

#include "mem/buffer.h"
#include "net/socket.h"
#include "rings.h"
#include "utils/error.h"

#include <cstdint>
#include <memory>
#include <net/ethernet.h>
#include <netinet/ether.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <span>
#include <stack>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>
#include <xdp/xsk.h>

/*
 * The UMEM (layer 7, backends): the page-aligned region of frames the kernel and the AF_XDP sockets share, its two
 * rings and the pool of free frames. User space posts free frames on the fill ring for the kernel to receive into;
 * the kernel returns sent frames on the completion ring. These rings are the first socket's; another socket of the
 * set has rings of its own. Half the frames are posted for receive by the sockets, each its share on its fill ring;
 * the other half back transmissions. `socket.h` moves frames between the rings and the pool.
 */

namespace commpass::backends::afxdp {

/**
 * A UMEM: the memory region the kernel and this process share, cut into the frames the AF_XDP sockets send and
 * receive. The class owns the region, the libxdp handle over it and the pool of free frames.
 */
class Umem {
 public:
  /** The size of a frame in bytes: libxdp's default, one page. */
  static constexpr std::uint32_t DEFAULT_FRAME_SIZE = XSK_UMEM__DEFAULT_FRAME_SIZE;

 private:
  /** The type of `xsk_umem__delete`: the deleter of the `unique_ptr` that holds the libxdp handle. */
  using raw_destructor = decltype(&::xsk_umem__delete);

  /** The fill ring: the frames posted for the kernel to receive into (a producer ring, user space fills it). */
  RingProd m_fill_ring{};

  /** The completion ring: the frames the kernel has sent, back for the pool (a consumer ring, the kernel fills it). */
  RingCons m_completion_ring{};

  /** The region of the frames, owned here and freed with the UMEM. */
  mem::OwnedBuffer m_buffer;

  /** The libxdp handle of the UMEM, deleted with it. */
  std::unique_ptr<struct xsk_umem, raw_destructor> m_umem;

  /** The pool: the UMEM offsets of the frames that are free. */
  std::vector<std::uint64_t> m_free_frames;

  /**
   * Total frame count of this UMEM (`Options::afxdp_umem_frames`); half of it is posted for receive by the sockets,
   * each its share on its fill ring.
   */
  std::uint32_t m_slot_count;

  /**
   * Allocate `bytes` of page-aligned memory for the frames (the kernel maps the region by pages).
   * \throws `EnvironmentError` (`allocation`) when `posix_memalign` fails.
   * \throws `EnvironmentError` (`xdp-setup`) when the memory returned is not page-aligned.
   */
  static std::uint8_t *allocate_buffer(std::uint32_t bytes);

 public:
  /**
   * Allocates a region of `slot_count` frames, registers it with the kernel and puts every frame in the pool.
   * \throws `ConfigError` (`invalid-option`) when `slot_count` is not a power of two of at least twice the default
   *         ring size.
   * \throws `EnvironmentError` (`xdp-setup`) when the kernel refuses the UMEM or the memory is not page-aligned.
   * \throws `EnvironmentError` (`allocation`) when the allocator refuses.
   */
  explicit Umem(std::uint32_t slot_count);

  /** Total frame count (`Options::afxdp_umem_frames`); half is posted for receive. */
  [[nodiscard]] std::uint32_t slot_count() const noexcept { return m_slot_count; }

  /** Not default-constructible, copyable or movable: the kernel and the sockets hold the region's address. */
  Umem() = delete;
  Umem(const Umem &) = delete;
  Umem(Umem &&) = delete;
  ~Umem() = default;

  /** The fill ring the kernel created with the UMEM: the first socket's (the others create their own, \see Socket). */
  [[nodiscard]] RingProd &fill_ring() { return m_fill_ring; }

  /** The completion ring the kernel created with the UMEM: the first socket's, the one that sends. */
  [[nodiscard]] RingCons &completion_ring() { return m_completion_ring; }

  /** The libxdp handle, which the UMEM keeps owning: what `xsk_socket__create` takes. */
  [[nodiscard]] const std::unique_ptr<struct xsk_umem, raw_destructor> &raw() const { return m_umem; }

  /** The whole region of frames, which the UMEM keeps owning: a frame is a slice of it. */
  [[nodiscard]] mem::OwnedBuffer &buffer() { return m_buffer; }

  /**
   * The UMEM offset of a pointer into the region: what the rings' descriptors carry.
   * \param pointer a pointer inside the UMEM
   * \return the offset from the region's start
   */
  [[nodiscard]] std::uint64_t offset_of(const std::uint8_t *pointer) const noexcept {
    return pointer - m_buffer.data();
  }

  /**
   * Takes a frame out of the pool; the caller owns it until `release_frame`. Not atomic: the loop thread only. The
   * callers are `acquire_buffer` (the backend's `create_packet`), the socket's fill-ring top-up and its replacement
   * frame.
   * \return the frame's offset in the UMEM
   * \throws `ConfigError` (`capacity`) when the pool is empty.
   */
  std::uint64_t acquire_frame() {
    if (m_free_frames.empty()) {
      throw ConfigError(ErrorCode::CAPACITY, "UMEM frame pool exhausted");
    }
    const std::uint64_t address = m_free_frames.back();
    m_free_frames.pop_back();
    return address;
  }

  /**
   * The base of the frame an address belongs to. A descriptor's address, from the RX or the completion ring, points
   * past the frame's headroom, and the pool holds frame bases. The frame size is a power of two, so the base is the
   * address with the bits below the frame size cleared.
   */
  [[nodiscard]] static constexpr std::uint64_t frame_base(std::uint64_t address) noexcept {
    return address & ~static_cast<std::uint64_t>(DEFAULT_FRAME_SIZE - 1);
  }

  /** Return a frame to the pool; any address inside the frame names it. Not atomic: the socket's thread only. */
  void release_frame(std::uint64_t address) { m_free_frames.push_back(frame_base(address)); }

  /** How many frames the pool holds. */
  [[nodiscard]] std::uint32_t free_frames() const { return m_free_frames.size(); }

  /**
   * Takes a frame out of the pool and returns a view of its first `size` bytes. The caller owns the frame until it is
   * sent or released.
   * \param size the bytes the caller needs, at most a frame
   * \return the view, which starts at the frame's base
   * \throws `ConfigError` (`payload-too-large`) when the requested size is larger than the frame size.
   */
  [[nodiscard]] mem::ViewBuffer acquire_buffer(std::size_t size = DEFAULT_FRAME_SIZE) {
    if (size > DEFAULT_FRAME_SIZE) {
      throw ConfigError(ErrorCode::PAYLOAD_TOO_LARGE, "Requested buffer size is larger than the frame size");
    }
    return m_buffer.slice(acquire_frame(), size);
  }
};

}  // namespace commpass::backends::afxdp
