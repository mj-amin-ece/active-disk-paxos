#pragma once

#include "mem/arena_geometry.h"
#include "mem/buffer.h"
#include "utils/error.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <memory>
#include <span>
#include <stdexcept>
#include <unistd.h>
#include <vector>

/*
 * The arena (layer 1, mem): one page-aligned block cut into three areas of equal slots (receive, send, landing), each a
 * pool with an O(1) free list. The UDP and RDMA backends take their packets from it, and the RDMA backend registers its
 * areas as memory regions. The loop thread alone touches it: the registers' one-sided writes land in the landing area
 * through the NIC, not through this code.
 */

namespace commpass::mem {
/** One pool of equal slots: its slot index space starts at `first` in the arena. */
struct ArenaArea {
  /** Not in the free list (a link of a slot that is acquired, or the end of the list). */
  static constexpr std::uint32_t NONE = ~0U;
  std::size_t first;
  std::vector<mem::ViewBuffer> buffers;

  // The free list: a doubly linked list through two index arrays. Acquiring any free index (the receive path
  // re-acquires a specific slot), releasing and first_available are O(1). A released slot goes to the head, so it
  // is handed out again first, cache-warm. `acquired` is the state the acquire and release checks throw on.
  std::vector<std::uint32_t> next, prev;
  std::vector<bool> acquired;
  std::uint32_t head{NONE};
  std::size_t free_count{0};

  /** An area of `buffers` slots whose first slot is slot `first` of the arena; every slot free, in index order. */
  ArenaArea(std::size_t first, std::vector<mem::ViewBuffer> buffers)
      : first(first), buffers(std::move(buffers)), next(this->buffers.size(), NONE), prev(this->buffers.size(), NONE),
        acquired(this->buffers.size(), false), free_count(this->buffers.size()) {
    // Every slot free, in index order (the first poll and the first sends walk the arena front to back).
    const auto n = static_cast<std::uint32_t>(this->buffers.size());
    for (std::uint32_t i = 0; i < n; ++i) {
      next[i] = i + 1 < n ? i + 1 : NONE;
      prev[i] = i > 0 ? i - 1 : NONE;
    }
    head = n > 0 ? 0 : NONE;
  }

  /** Take slot `i` out of the free list (it must be in it): O(1) through its two links. */
  void unlink(std::uint32_t i) noexcept {
    if (prev[i] != NONE) {
      next[prev[i]] = next[i];
    } else {
      head = next[i];
    }
    if (next[i] != NONE) {
      prev[next[i]] = prev[i];
    }
    next[i] = prev[i] = NONE;
    --free_count;
  }

  /** Put slot `i` at the head of the free list: the next acquisition hands it out first (cache-warm). */
  void push_front(std::uint32_t i) noexcept {
    prev[i] = NONE;
    next[i] = head;
    if (head != NONE) {
      prev[head] = i;
    }
    head = i;
    ++free_count;
  }
};

/**
 * A contiguous, page-aligned block of memory split into slots. A slot is acquired, used for one operation and
 * released for reuse.
 *
 * The block holds three areas, in this order:
 * - BufferType::RECEIVE: the slots received frames are read into (and, on RDMA, posted as receives).
 * - BufferType::SEND: the slots frames are built in and sent from.
 * - BufferType::LANDING: the slots a peer's one-sided write lands in and a one-sided read's data arrives in. They
 *   are the landing rings of the registers' one-sided plane.
 * Each area is a region of `m_total_buffer` cut into a fixed number of slots. A slot holds `slot_bytes()` bytes, and
 * the slots are `stride()` apart.
 *
 * =========================================================================
 * =                            m_total_buffer                             =
 * =========================================================================
 * |       RECEIVE area       |       SEND area       |     LANDING area      |
 * |_______________________|_______________________|_______________________|
 * |__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|__|
 *                            Individual slots
 */
class BufferedArena {
 public:
  /** The area a slot belongs to: the three areas, in their order in the block. */
  enum class BufferType : std::uint8_t {
    RECEIVE,
    SEND,
    LANDING,
  };

  /** One area per BufferType, in its order. */
  static constexpr std::size_t AREAS = 3;

  /**
   * The default size of the receive pool, in slots: `DEFAULT_RECEIVE_SLOTS`, the one definition.
   *
   * It is sized to keep many requests in flight on the RDMA backend. There it also sets the depth of the receive
   * completion queue, the shared receive queue's `max_wr` and the pool of posted receives. A node that forwards each
   * request to every peer and collects their replies absorbs, per concurrent request, one inbound request plus one
   * reply from every peer. So the pool has to exceed the offered concurrency comfortably. UDP has the kernel socket
   * buffer in front as well; AF_XDP uses its own UMEM, not this arena. On RDMA the top half of the area is the
   * hardware multicast group's receive ring (`BaseContext::multicast_receive_slots_of`) and the bottom half the unicast
   * queues'. The group carries every multicast of such a node, so its ring must absorb the same concurrency as the
   * unicast queues.
   */
  static constexpr int RECEIVE_BUFFERS = static_cast<int>(DEFAULT_RECEIVE_SLOTS);

  /**
   * The default size of the send pool, in slots: `DEFAULT_SEND_SLOTS`, half the receive pool. On RDMA each send in
   * flight holds a slot until its completion is reaped, so the pool bounds the sends a node has in flight.
   */
  static constexpr int SEND_BUFFERS = static_cast<int>(DEFAULT_SEND_SLOTS);

  /**
   * The default size of the landing pool, in slots: `DEFAULT_LANDING_SLOTS`. A landing slot is where a peer's
   * one-sided write lands and a one-sided read's data arrives. The one-sided heartbeat of `examples/fd.cpp` takes two
   * per node, so sixteen serve a cluster of eight.
   */
  static constexpr int LANDING_BUFFERS = static_cast<int>(DEFAULT_LANDING_SLOTS);

  /** The default size of a slot, in bytes: `DEFAULT_SLOT_BYTES`. */
  static constexpr int BUFFER_SIZE = static_cast<int>(DEFAULT_SLOT_BYTES);

  /**
   * The stride of the default geometry, the distance between two slots' starts: the cache-line multiple above
   * BUFFER_SIZE. Every slot then starts on a cache line, and a payload at an eight-byte offset is aligned for an
   * eight-byte type. On a 1500-byte stride the body of every odd slot would sit four bytes off. The bytes between
   * BUFFER_SIZE and the stride are padding nobody reads or sends. An arena of another geometry has its own stride
   * (\see stride).
   */
  static constexpr int SLOT_STRIDE = 1536;
  static_assert(SLOT_STRIDE >= BUFFER_SIZE && SLOT_STRIDE % 64 == 0,
                "a slot's stride covers its bytes and keeps the cache line");
  static_assert(stride_of(BUFFER_SIZE) == SLOT_STRIDE, "the default geometry's stride is the constant");

 private:
  /** The geometry this arena was built from: the slot size and the three pools. */
  ArenaGeometry m_geometry;

  /** The slot's stride, `stride_of(m_geometry.slot_bytes)`; declared before the block it sizes. */
  std::size_t m_stride;
  // The entire memory region.
  mem::OwnedBuffer m_total_buffer;

  // The sub-areas, in BufferType order: RECEIVE, SEND, LANDING.
  std::array<ArenaArea, AREAS> m_areas;

  template<BufferType Type>
  [[nodiscard]] ArenaArea &area() noexcept {
    return m_areas[static_cast<std::size_t>(Type)];
  }

  template<BufferType Type>
  [[nodiscard]] const ArenaArea &area() const noexcept {
    return m_areas[static_cast<std::size_t>(Type)];
  }

  /**
   * Allocate the block: `bytes` of page-aligned, zeroed memory (`memalign`; the RDMA memory regions and the kernel's
   * page tables want page-aligned areas). \throws `EnvironmentError` (`allocation`) when it fails.
   */
  static std::uint8_t *allocate_page_aligned(std::size_t bytes);

  /** Build the views of `slots` consecutive slots of the block, from slot `first_slot` on; none for a zero pool. */
  std::vector<mem::ViewBuffer> slots_from(std::size_t slots, std::size_t first_slot);

 public:
  /**
   * An arena of `geometry`'s slots and pools. The slot's stride is the cache-line multiple above `slot_bytes`. A pool
   * may be zero.
   * \throws `EnvironmentError` (`allocation`) when the block cannot be allocated.
   */
  explicit BufferedArena(const ArenaGeometry &geometry)
      : m_geometry(geometry), m_stride(stride_of(geometry.slot_bytes)),
        m_total_buffer((geometry.receive_slots + geometry.send_slots + geometry.landing_slots) * m_stride,
                       BufferedArena::allocate_page_aligned, free),
        m_areas{ArenaArea(0, slots_from(geometry.receive_slots, 0)),
                ArenaArea(geometry.receive_slots, slots_from(geometry.send_slots, geometry.receive_slots)),
                ArenaArea(geometry.receive_slots + geometry.send_slots,
                          slots_from(geometry.landing_slots, geometry.receive_slots + geometry.send_slots))} {}

  /** An arena of `BUFFER_SIZE` slots in three pools of the caller's sizes. */
  BufferedArena(std::size_t receive, std::size_t send, std::size_t landing)
      : BufferedArena(ArenaGeometry{.slot_bytes = BUFFER_SIZE,
                                    .receive_slots = receive,
                                    .send_slots = send,
                                    .landing_slots = landing}) {}

  /** An arena of the default geometry: `ArenaGeometry{}`. */
  BufferedArena() : BufferedArena(ArenaGeometry{}) {}

  /** The geometry this arena was built from. */
  [[nodiscard]] const ArenaGeometry &geometry() const noexcept { return m_geometry; }

  /** The bytes a slot holds. */
  [[nodiscard]] std::size_t slot_bytes() const noexcept { return m_geometry.slot_bytes; }

  /** The slot's stride (the cache-line multiple above `slot_bytes`): a peer's landing address is `base + slot *
   * stride`. */
  [[nodiscard]] std::size_t stride() const noexcept { return m_stride; }

  /** The receive pool's slots. */
  [[nodiscard]] std::size_t receive_slots() const noexcept { return m_geometry.receive_slots; }

  /** The send pool's slots. */
  [[nodiscard]] std::size_t send_slots() const noexcept { return m_geometry.send_slots; }

  /** The landing pool's slots. */
  [[nodiscard]] std::size_t landing_slots() const noexcept { return m_geometry.landing_slots; }

  /**
   * The view of slot `slot` of the area `Type`, for a reader of a const arena. \see buffer
   * \tparam Type the area
   * \param slot the slot's index in the area
   * \throws `LogicError` (`out-of-range`) when the index is past the area: a read past the end of the area's
   * vector would be undefined behaviour.
   */
  template<BufferType Type>
  [[nodiscard]] const mem::ViewBuffer &buffer(std::size_t slot) const {
    const auto &buffers = area<Type>().buffers;
    if (slot >= buffers.size()) [[unlikely]] {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "arena: slot index past the area");
    }
    return buffers[slot];
  }

  /**
   * The view of slot `slot` of the area `Type`: `slot_bytes()` bytes of the block. The arena owns the bytes and the
   * view. The caller reads and writes the bytes through it while the arena lives.
   * \tparam Type the area
   * \param slot the slot's index in the area
   * \throws `LogicError` (`out-of-range`) when the index is past the area.
   */
  template<BufferType Type>
  [[nodiscard]] mem::ViewBuffer &buffer(std::size_t slot) {
    auto &buffers = area<Type>().buffers;
    if (slot >= buffers.size()) [[unlikely]] {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "arena: slot index past the area");
    }
    return buffers[slot];
  }

  /** The first byte of the whole block, which the arena owns: the three areas follow in order. */
  [[nodiscard]] mem::OwnedBuffer::pointer data() noexcept { return m_total_buffer.data(); }

  /** The first byte of the whole block, read-only. \see data */
  [[nodiscard]] mem::OwnedBuffer::const_pointer data() const noexcept { return m_total_buffer.data(); }

  /** The size of the whole block in bytes: every slot of the three areas on its stride. */
  [[nodiscard]] std::size_t size() const noexcept { return m_total_buffer.size(); }

  /**
   * The bytes of one area, contiguous and in BufferType order. The RDMA backend registers the receive and send
   * areas as one region with local access only, and the landing area as its own, remotely writable region. Empty
   * for a zero pool.
   */
  [[nodiscard]] std::span<std::uint8_t> area_bytes(BufferType type) noexcept {
    const ArenaArea &area_of = m_areas[static_cast<std::size_t>(type)];
    return {m_total_buffer.data() + (area_of.first * m_stride), area_of.buffers.size() * m_stride};
  }

  /** The bytes of one area, read-only (the slots on their stride, the padding included). \see area_bytes */
  [[nodiscard]] std::span<const std::uint8_t> area_bytes(BufferType type) const noexcept {
    const ArenaArea &area_of = m_areas[static_cast<std::size_t>(type)];
    return {m_total_buffer.data() + (area_of.first * m_stride), area_of.buffers.size() * m_stride};
  }

  /** Whether `buffer` lies entirely inside this arena's block. */
  [[nodiscard]] bool is_valid(const mem::ViewBuffer &buffer) const;

  /**
   * Finds the area and the index of the slot `buffer` starts on. The slot number is the byte offset divided by the
   * stride, and the area is the one whose index range holds it, so the pools may differ in size.
   * \param buffer a view that starts at a slot's first byte
   * \return the area and the slot's index in it
   * \throws `LogicError` (`foreign-buffer`) when the buffer is not part of this arena or does not start on a slot.
   */
  [[nodiscard]] std::pair<BufferType, std::size_t> find_buffer(const mem::ViewBuffer &buffer) const;

  /**
   * Whether `buffer` is a slot of the area `Type`.
   * \throws `LogicError` (`foreign-buffer`) when the buffer is not part of this arena or does not start on a slot.
   */
  template<BufferType Type>
  [[nodiscard]] bool is_type(const mem::ViewBuffer &buffer) const {
    return find_buffer(buffer).first == Type;
  }

  /**
   * Takes slot `slot` of the area `Type` out of its free list. The slot belongs to the caller until `release`, and a
   * second `acquire` of it throws.
   * \tparam Type the area
   * \param slot the slot's index in the area
   * \throws `LogicError` (`slot-state`) when the slot is already acquired.
   * \throws `LogicError` (`out-of-range`) when the index is past the area.
   */
  template<BufferType Type>
  void acquire(std::size_t slot) {
    ArenaArea &pool = area<Type>();
    if (slot >= pool.buffers.size()) [[unlikely]] {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "arena: slot index past the area");
    }
    if (pool.acquired[slot]) [[unlikely]] {
      throw LogicError(ErrorCode::SLOT_STATE, "Buffer already acquired");
    }
    pool.acquired[slot] = true;
    pool.unlink(static_cast<std::uint32_t>(slot));
  }

  /**
   * Gives slot `slot` of the area `Type` back: it goes to the head of the free list and is handed out again first.
   * \tparam Type the area
   * \param slot the slot's index in the area
   * \throws `LogicError` (`slot-state`) when the slot is already released.
   * \throws `LogicError` (`out-of-range`) when the index is past the area.
   */
  template<BufferType Type>
  void release(std::size_t slot) {
    ArenaArea &pool = area<Type>();
    if (slot >= pool.buffers.size()) [[unlikely]] {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "arena: slot index past the area");
    }
    if (!pool.acquired[slot]) [[unlikely]] {
      throw LogicError(ErrorCode::SLOT_STATE, "Buffer already released");
    }
    pool.acquired[slot] = false;
    pool.push_front(static_cast<std::uint32_t>(slot));
  }

  /**
   * Whether slot `slot` of the area `Type` is free, that is, not acquired.
   * \tparam Type the area
   * \param slot the slot's index in the area
   * \throws `LogicError` (`out-of-range`) when the index is past the area.
   */
  template<BufferType Type>
  [[nodiscard]] bool available(std::size_t slot) const {
    const ArenaArea &pool = area<Type>();
    if (slot >= pool.acquired.size()) [[unlikely]] {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "arena: slot index past the area");
    }
    return !pool.acquired[slot];
  }

  /** The slots of the area not acquired: the free list's length. */
  template<BufferType Type>
  [[nodiscard]] std::size_t free_count() const noexcept {
    return area<Type>().free_count;
  }

  /**
   * The first available slot of the area: the head of its free list, the slot released most recently, in O(1). The
   * slot stays free until the caller acquires it.
   * \tparam Type the area
   * \return the slot's index in the area
   * \throws `ConfigError` (`capacity`) when no slot is available.
   */
  template<BufferType Type>
  [[nodiscard]] std::size_t first_available() const {
    const ArenaArea &pool = area<Type>();
    if (pool.head == ArenaArea::NONE) [[unlikely]] {
      throw ConfigError(ErrorCode::CAPACITY, "No available buffer");
    }
    return pool.head;
  }
};

}  // namespace commpass::mem
