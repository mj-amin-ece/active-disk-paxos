#pragma once

#include "mem/buffer.h"
#include "net/header/frame_header.h"
#include "net/header/headers.h"
#include "utils/serializable.h"
#include "utils/types.h"

#include <utility>

/*
 * A packet (layer 2, net): a buffer read as headers followed by a body, the headers' length recorded so the body and
 * each header are reached by offset. The backends build their frames in packets of their arena's slots and hand
 * received ones up as `Frame`s; `Packet` is the buffer itself with the offset.
 */

namespace commpass::net {

/**
 * A buffer read as a series of headers followed by a body. The class is not specialised on the headers, so it serves
 * whatever they are. A packet is created with the tuple of headers it carries, or with the body's offset from the
 * start of the buffer. The class derives from its storage: a packet is a buffer with a few more methods.
 *
 * \tparam Storage the buffer the packet keeps its bytes in; a packet may own its buffer.
 * \par Example
 * `Packet<mem::ViewBuffer>`: a packet over a view of an arena's slot.
 */
template<typename Storage>
  requires mem::Buffer<Storage>
class Packet : public Storage {
 private:
  /** The headers' length in bytes, which is the body's offset. `create` computes it from the tuple of headers. */
  std::size_t m_header_bytes = 0;

 public:
  /**
   * A packet over `bytes`, moved in, whose headers are the tuple `HT`.
   * \tparam HT the tuple of headers the packet carries
   * \param bytes the buffer that holds the packet's bytes
   */
  template<typename HT = HeadersTuple<>>
  static Packet<Storage> create(Storage &&bytes) {
    return Packet<Storage>(std::move(bytes), HT::size);
  }

  /**
   * A packet over a copy of `bytes`, whose headers are the tuple `HT`. A copied view is the same memory.
   * \tparam HT the tuple of headers the packet carries
   * \param bytes the buffer that holds the packet's bytes
   */
  template<typename HT = HeadersTuple<>>
  static Packet<Storage> create(Storage &bytes) {
    return Packet<Storage>(bytes, HT::size);
  }

  /**
   * A packet over `bytes`, moved in, whose body starts `header_bytes` in.
   * \param bytes the buffer that holds the packet's bytes
   * \param header_bytes the headers' length in bytes
   */
  explicit Packet(Storage &&bytes, std::size_t header_bytes)
      : Storage(std::move(bytes)), m_header_bytes(header_bytes) {}

  /**
   * A packet over a copy of `bytes`, whose body starts `header_bytes` in.
   * \param bytes the buffer that holds the packet's bytes
   * \param header_bytes the headers' length in bytes
   */
  explicit Packet(Storage &bytes, std::size_t header_bytes) : Storage(bytes), m_header_bytes(header_bytes) {}

  /** The buffer that holds the packet's bytes, headers and body: the packet itself, seen as its storage. */
  [[nodiscard]] Storage &buffer() { return *this; }

  /** The buffer, read-only. */
  [[nodiscard]] const Storage &buffer() const { return *this; }

  /** Move the buffer out: the packet is spent. */
  [[nodiscard]] Storage to_buffer() { return std::move(*this); }

  /** The headers' length in bytes: where the body starts. */
  [[nodiscard]] std::size_t header_bytes() const { return m_header_bytes; }

  /**
   * The body as a `T`: a reference into the packet's buffer, after the headers.
   * \tparam T the type the body is read as
   * \throws `LogicError` (`out-of-range`) when the buffer is shorter than the headers plus `sizeof(T)`.
   */
  template<typename T>
  [[nodiscard]] T &get_body() {
    return this->template get<T>(m_header_bytes);
  }

  /** The body as a `T`, read-only. \see get_body */
  template<typename T>
  [[nodiscard]] const T &get_body() const {
    return this->template get<T>(m_header_bytes);
  }

  /**
   * The header `Hdr` of the layout `HeadersTuple`, at its offset in the buffer.
   * \throws `LogicError` (`out-of-range`) when the buffer is too short for it.
   */
  template<typename Hdr, typename HeadersTuple>
  [[nodiscard]] Hdr &get_header() {
    return this->template get<Hdr>(HeadersTuple::template offset<Hdr>());
  }
};

/**
 * The commpass frame header of a packet a backend built or received: the last eight bytes of its headers.
 * \throws `LogicError` (`out-of-range`) when the packet's headers have no room for one.
 */
template<typename Storage>
[[nodiscard]] FrameHeader &frame_header(Packet<Storage> &packet) {
  return packet.template get<FrameHeader>(packet.header_bytes() - FrameHeader::size);
}

/** The frame header of a packet, read-only. \see frame_header */
template<typename Storage>
[[nodiscard]] const FrameHeader &frame_header(const Packet<Storage> &packet) {
  return packet.template get<FrameHeader>(packet.header_bytes() - FrameHeader::size);
}

}  // namespace commpass::net
