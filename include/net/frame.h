#pragma once

#include "mem/buffer.h"
#include "net/packet.h"
#include "net/position.h"
#include "utils/error.h"

#include <atomic>
#include <concepts>
#include <cstddef>
#include <memory>
#include <utility>

/*
 * A received frame (layer 2, net): the sender's position and the packet, borrowed from the backend's memory for the
 * length of the callback, or taken. A taken frame's slot stays the holder's until its `Held` dies and hands it back
 * through the owner. A frame is what a backend's `poll` hands the loop and the loop hands a routine.
 */

namespace commpass::net {

/**
 * What a taken frame's slot is released through: the backend that owns the slot (`backends::Backend` implements
 * it). The release is the loop thread's call, a `Held`'s destructor. Another thread's call is counted by the
 * owner, not honoured (`Stats::leaked_releases`).
 */
class SlotOwner {
 public:
  virtual ~SlotOwner() = default;

  /** Returns the slot to its pool: the owner re-posts it at its next poll. */
  virtual void release(std::size_t slot) noexcept = 0;
};

/**
 * A taken frame: the sender, the packet (a view of the slot the holder keeps) and the slot's owner. Movable,
 * not copyable; the destructor releases the slot to its owner once. A protocol that batches keeps a vector of
 * them and releases by dropping them.
 */
class Held {
 private:
  SlotOwner *m_owner{nullptr};
  std::size_t m_slot{0};
  Position m_sender;
  Packet<mem::ViewBuffer> m_packet;

  /** The owner's liveness token (a backend's; null for an owner without one): a Held that outlives its backend releases
   * nothing. */
  std::shared_ptr<std::atomic<bool>> m_alive;

 public:
  /** The frame `take()` built: the slot of `owner`, the sender, a view of the packet and the owner's liveness token
   * (the taken frame pays the one copy). */
  Held(SlotOwner &owner, std::size_t slot, Position sender, Packet<mem::ViewBuffer> packet,
       std::shared_ptr<std::atomic<bool>> alive = nullptr) noexcept
      : m_owner(&owner), m_slot(slot), m_sender(sender), m_packet(std::move(packet)), m_alive(std::move(alive)) {}

  Held(const Held &) = delete;
  Held &operator=(const Held &) = delete;

  /** Takes over `other`'s slot: the moved-from Held owns nothing and releases nothing. */
  Held(Held &&other) noexcept
      : m_owner(std::exchange(other.m_owner, nullptr)), m_slot(other.m_slot), m_sender(other.m_sender),
        m_packet(std::move(other.m_packet)), m_alive(std::move(other.m_alive)) {}

  /** Releases what this Held held, then takes over `other`'s slot. */
  Held &operator=(Held &&other) noexcept {
    if (this != &other) {
      release_now();
      m_owner = std::exchange(other.m_owner, nullptr);
      m_slot = other.m_slot;
      m_sender = other.m_sender;
      m_packet = std::move(other.m_packet);
      m_alive = std::move(other.m_alive);
    }
    return *this;
  }

  /** Releases the slot to its owner (once). */
  ~Held() { release_now(); }

  /** The sender's position. */
  [[nodiscard]] Position sender() const noexcept { return m_sender; }

  /** The slot this Held keeps. */
  [[nodiscard]] std::size_t slot() const noexcept { return m_slot; }

  /** Whether the owner is still there to release to (a backend's token; an owner without one counts as alive). */
  [[nodiscard]] bool owner_alive() const noexcept {
    return m_alive == nullptr || m_alive->load(std::memory_order_acquire);
  }

  /** The packet: the headers' length and the body by offset, over the held slot. */
  [[nodiscard]] Packet<mem::ViewBuffer> &packet() noexcept { return m_packet; }

  /** The packet, read-only. */
  [[nodiscard]] const Packet<mem::ViewBuffer> &packet() const noexcept { return m_packet; }

  /** The body as a `T`, after the headers. \throws `LogicError` (`out-of-range`) when the frame is shorter than the
   * headers plus `sizeof(T)`. */
  template<typename T>
  [[nodiscard]] T &get() {
    return m_packet.template get_body<T>();
  }

  /** The body as a `T`, read-only. \see get */
  template<typename T>
  [[nodiscard]] const T &get() const {
    return m_packet.template get_body<T>();
  }

 private:
  /** Releases the slot to its owner once, or logs a WARNING when the owner is gone. Out of line: the taken path's
   * cost, kept out of every destructor's inlining. */
  void release_now() noexcept;
};

/**
 * A received frame: the sender's position and the packet (headers and body). The buffer is borrowed from the
 * backend (`ViewBuffer`, the default) and is valid until the receive callback returns, unless the routine takes
 * the frame (`take`). The slot is then the holder's until the `Held` dies. A frame built with its owner and slot
 * is takable; one built from a packet alone is not. Nor is one the routine table marked (`forbid_take`: a tag an
 * ack re-sends, since the ack's re-send owns the frame). The common path pays one flag test per frame: no
 * reference count, no copy. The sender is a `Position`; the record behind it is `cluster.remote(frame.sender())`,
 * looked up only when a name or address is wanted.
 */
template<typename Storage = mem::ViewBuffer>
  requires mem::Buffer<Storage>
class Frame {
 private:
  Position m_sender;
  Packet<Storage> m_packet;
  SlotOwner *m_owner{nullptr};
  std::size_t m_slot{0};
  bool m_taken{false};
  bool m_forbidden{false};

  /** The owner's liveness token, read by `take()` alone (a pointer: the borrowed frame pays no copy). */
  const std::shared_ptr<std::atomic<bool>> *m_alive{nullptr};

 public:
  /** A frame from `sender` over a copy of `packet` (a view: the same memory); nobody owns it, so it is not takable. */
  Frame(Position sender, Packet<Storage> &packet) : m_sender(sender), m_packet(packet) {}

  /** A frame from `sender` over `packet`, moved in; not takable. */
  Frame(Position sender, Packet<Storage> &&packet) : m_sender(sender), m_packet(std::move(packet)) {}

  /** A backend's frame: `slot` of `owner`, takable; `alive` the owner's liveness token for the Held (null: the owner
   * outlives every Held). */
  Frame(Position sender, Packet<Storage> &packet, SlotOwner &owner, std::size_t slot,
        const std::shared_ptr<std::atomic<bool>> *alive = nullptr)
      : m_sender(sender), m_packet(packet), m_owner(&owner), m_slot(slot), m_alive(alive) {}

  Frame(Frame &&) noexcept = default;
  ~Frame() = default;

  /** The sender's position. */
  [[nodiscard]] Position sender() const noexcept { return m_sender; }

  /** The payload type's tag, from the frame header (the last eight bytes of the headers). */
  [[nodiscard]] std::uint16_t tag() const { return frame_header(m_packet).tag(); }

  /** The packet's buffer: headers and body. */
  [[nodiscard]] Storage &buffer() { return m_packet.buffer(); }

  /** The packet's buffer, read-only. */
  [[nodiscard]] const Storage &buffer() const { return m_packet.buffer(); }

  /** The packet: the headers' length and the body by offset. */
  [[nodiscard]] Packet<Storage> &packet() { return m_packet; }

  /** The packet, read-only. */
  [[nodiscard]] const Packet<Storage> &packet() const { return m_packet; }

  /** The body as a `T`, after the headers. \throws `LogicError` (`out-of-range`) when the frame is shorter than the
   * headers plus `sizeof(T)`. */
  template<typename T>
  [[nodiscard]] T &get() {
    return m_packet.template get_body<T>();
  }

  /** The body as a `T`, read-only. \see get */
  template<typename T>
  [[nodiscard]] const T &get() const {
    return m_packet.template get_body<T>();
  }

  /** The slot this frame sits in (meaningful when an owner built it). */
  [[nodiscard]] std::size_t slot() const noexcept { return m_slot; }

  /** Whether `take()` would succeed: an owner, not forbidden, not taken yet. */
  [[nodiscard]] bool takable() const noexcept { return m_owner != nullptr && !m_forbidden && !m_taken; }

  /** Whether the frame was taken: what the backend reads after the callback to leave the slot alone. */
  [[nodiscard]] bool taken() const noexcept { return m_taken; }

  /** Mark the frame not takable: the routine table's mark for a tag an ack re-sends (library-internal). */
  void forbid_take() noexcept { m_forbidden = true; }

  /**
   * Take the frame: the slot stays the holder's until the Held is destroyed. Once per frame.
   * \throws `LogicError` (`taken-twice`) when the frame was taken already.
   * \throws `LogicError` (`frame-not-takable`) when nobody owns the frame, or its tag is one an ack re-sends.
   */
  [[nodiscard]] Held take()
    requires std::same_as<Storage, mem::ViewBuffer>
  {
    if (m_taken) {
      throw LogicError(ErrorCode::FRAME_TAKEN_TWICE, "frame: taken twice (take once, keep the Held)");
    }
    if (m_owner == nullptr) {
      throw LogicError(ErrorCode::FRAME_NOT_TAKABLE,
                       "frame: not takable (nobody owns its slot: a frame built from a packet alone)");
    }
    if (m_forbidden) {
      throw LogicError(
          ErrorCode::FRAME_NOT_TAKABLE,
          "frame: not takable (an ack re-sends the frames of this tag; register the receive on a tag without an ack, or copy)");
    }
    m_taken = true;
    return Held{*m_owner, m_slot, m_sender, m_packet, m_alive != nullptr ? *m_alive : nullptr};
  }
};

}  // namespace commpass::net
