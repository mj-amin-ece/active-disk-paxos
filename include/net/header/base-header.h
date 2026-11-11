#pragma once

#include <cstddef>
#include <utility>

/*
 * The common wrapper of the packet headers (layer 2, net): a C struct from the system headers (`ethhdr`, `iphdr`,
 * `udphdr`, `ibv_grh`) wrapped in a class of the same layout. The bytes of a received packet are read through the
 * class's accessors, and a packet to send is built through its setters. The four wrappers are the files beside this
 * one; `headers.h` lists them in a backend's wire order.
 */

namespace commpass::net {

/**
 * The base of every header wrapper: it holds the C struct and exposes it. A wrapper has the struct's layout
 * (standard layout, the same size: `utils::is_transparent_v`), so a `reinterpret_cast` between the struct in a
 * packet and the wrapper is well defined. Copied and moved as the struct is (the defaults).
 * \tparam Hdr the C struct of the header's fields
 */
template<typename Hdr>
class Header {
 protected:
  /** The header's fields, as the C struct lays them out. */
  Hdr m_header;

 public:
  /** The header's size in bytes: the struct's. */
  static constexpr std::size_t size = sizeof(Hdr);

  /** The same: a header goes on the wire as it is in memory. */
  static constexpr std::size_t serialized_size = size;

  /** The C struct wrapped. */
  using header_type = Hdr;

  Header() = default;

  /** A wrapper holding a copy of `header`. */
  explicit Header(const Hdr &header) : m_header(header) {}

  /** A wrapper holding `header`, moved in. */
  explicit Header(Hdr &&header) noexcept : m_header(std::move(header)) {}

  Header(const Header &other) = default;
  Header(Header &&other) noexcept = default;
  Header &operator=(const Header &other) = default;
  Header &operator=(Header &&other) noexcept = default;
  ~Header() = default;

  /** The C struct, to read or set a field the wrapper has no accessor for. */
  [[nodiscard]] Hdr &get() noexcept { return m_header; }

  /** The C struct, read-only. */
  [[nodiscard]] const Hdr &get() const noexcept { return m_header; }
};

}  // namespace commpass::net
