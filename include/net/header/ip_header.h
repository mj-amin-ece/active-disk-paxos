#pragma once

#include "net/address/ip_address.h"
#include "net/header/base-header.h"
#include "utils/types.h"

#include <bit>
#include <cstdint>
#include <linux/types.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <utility>

/*
 * The IPv4 header (layer 2, net): `struct iphdr` read and written through the wrapper, and the header checksum the
 * AF_XDP backend computes for the frames it builds. The checksum is the one's-complement sum RFC 1071 defines, in the
 * arithmetic of Linux's `lib/checksum.c`. The UDP backend leaves the header to the kernel.
 */

namespace commpass::net {

namespace detail {

constexpr unsigned HALF_WORD_BITS = 16;      // a checksum is a 16-bit one's-complement sum
constexpr unsigned HALF_WORD_MASK = 0xffff;  // the low 16 bits of a 32-bit running sum
constexpr unsigned BYTE_MASK = 0xff;
constexpr unsigned long ODD_ADDRESS_BIT = 1;   // an address with bit 0 set is odd
constexpr unsigned long HALF_ALIGNED_BIT = 2;  // an address with bit 1 set is 2 but not 4 bytes aligned
constexpr int ODD_LENGTH_BIT = 1;              // a length with bit 0 set ends in a lone byte
constexpr int HALF_WORD_LENGTH_BIT = 2;        // a length with bit 1 set ends in a half word (past the whole words)
constexpr unsigned WORD_REMAINDER_MASK = 3;    // a length's low two bits: the bytes past the last whole word
constexpr unsigned BYTES_PER_WORD = 4;

/** A 32-bit running sum folded into 16 bits with the carries added back (RFC 1071's end-around carry). */
inline unsigned short fold_to_half_word(unsigned int sum) {
  sum = (sum & HALF_WORD_MASK) + (sum >> HALF_WORD_BITS);  // the high half added to the low: a carry may appear
  sum = (sum & HALF_WORD_MASK) + (sum >> HALF_WORD_BITS);  // and the carry, at most 1, added back
  return static_cast<unsigned short>(sum);
}

/**
 * The one's-complement sum of `length` bytes as 16-bit words (`do_csum` of Linux's `lib/checksum.c`). It takes
 * the odd leading byte, then reaches 2-byte alignment, then adds 4 bytes at a time with the carries, then the
 * trailing bytes. The result is byte-swapped back when the start was odd, so the sum is the one the receiver
 * computes on aligned data.
 */
inline unsigned int ones_complement_sum(const unsigned char *bytes, int length) {
  unsigned int result = 0;

  if (length <= 0) {
    return result;
  }

  const bool odd_start = (reinterpret_cast<unsigned long>(bytes) & ODD_ADDRESS_BIT) != 0;
  if (odd_start) {
    if constexpr (std::endian::native == std::endian::little) {
      result += *bytes;  // the lone byte is the low half of its word
    } else {
      result += (*bytes << utils::BITS_PER_BYTE);
    }
    length--;
    bytes++;
  }

  if (length >= 2) {
    if ((reinterpret_cast<unsigned long>(bytes) & HALF_ALIGNED_BIT) != 0) {
      // One half word brings the pointer to a word boundary.
      result += *reinterpret_cast<const unsigned short *>(bytes);
      length -= 2;
      bytes += 2;
    }

    if (std::cmp_greater_equal(length, BYTES_PER_WORD)) {
      // The whole words, four bytes at a time; `end` is where the last one ends.
      const unsigned char *end = bytes + (static_cast<unsigned int>(length) & ~WORD_REMAINDER_MASK);
      unsigned int carry = 0;

      do {
        const unsigned int word = *reinterpret_cast<const unsigned int *>(bytes);

        bytes += BYTES_PER_WORD;
        result += carry;
        result += word;
        carry = (word > result) ? 1 : 0;  // the addition wrapped: the carry goes into the next word
      } while (bytes < end);
      result += carry;
      result = (result & HALF_WORD_MASK) + (result >> HALF_WORD_BITS);
    }

    if ((length & HALF_WORD_LENGTH_BIT) != 0) {
      result += *reinterpret_cast<const unsigned short *>(bytes);  // a trailing half word
      bytes += 2;
    }
  }

  if ((length & ODD_LENGTH_BIT) != 0) {
    if constexpr (std::endian::native == std::endian::little) {
      result += *bytes;  // a trailing lone byte
    } else {
      result += (*bytes << utils::BITS_PER_BYTE);
    }
  }

  result = fold_to_half_word(result);
  if (odd_start) {
    // The two bytes swapped back.
    result = ((result >> utils::BITS_PER_BYTE) & BYTE_MASK) | ((result & BYTE_MASK) << utils::BITS_PER_BYTE);
  }
  return result;
}

}  // namespace detail

/**
 * The IPv4 header checksum: the complement of the one's-complement sum over the header's `ihl` 32-bit words, with
 * the checksum field itself zero (`ip_fast_csum` of Linux).
 */
inline __sum16 ip_fast_csum(const void *header, unsigned int ihl) {
  return static_cast<__sum16>(~detail::ones_complement_sum(static_cast<const unsigned char *>(header),
                                                           static_cast<int>(ihl * detail::BYTES_PER_WORD)));
}

/** The IPv4 header, 20 bytes without options: the addresses, the protocol, the total length, the checksum. */
class IpHeader : public Header<struct iphdr> {
 public:
  static constexpr unsigned IPV4 = 4;                 ///< the version field of an IPv4 header
  static constexpr unsigned IHL_WITHOUT_OPTIONS = 5;  ///< the header length in 32-bit words: 20 bytes, no options
  static constexpr unsigned DEFAULT_TTL = 64;         ///< the hop limit a frame starts with (Linux's default)

  IpHeader() = default;

  /** A wrapper holding a copy of `header`. */
  explicit IpHeader(const struct iphdr &header) : Header(header) {}

  /** A wrapper holding `header`, moved in. */
  explicit IpHeader(struct iphdr &&header) noexcept : Header(header) {}

  IpHeader(const IpHeader &other) = default;
  IpHeader(IpHeader &&other) noexcept = default;
  IpHeader &operator=(const IpHeader &other) = default;
  IpHeader &operator=(IpHeader &&other) noexcept = default;
  ~IpHeader() = default;

  /** Zero every field, then set version 4, `ihl` 5 (no options) and the default TTL. \return this header */
  IpHeader &reset();

  /** Set the source address. \return this header */
  IpHeader &set_from(const IpAddress &address);

  /** Set the destination address. \return this header */
  IpHeader &set_to(const IpAddress &address);

  /** Set the payload's protocol number (`IPPROTO_UDP`). \return this header */
  IpHeader &set_protocol(std::uint8_t protocol);

  /** Set the total length, header included, given in host order and written in network order. \return this header */
  IpHeader &set_total_length(std::uint16_t length);

  /**
   * Compute the header checksum over the header as it is now, with the field zeroed, and store it: call it after
   * every other field is set. \return this header
   */
  IpHeader &checksum();

  /** The source address. */
  [[nodiscard]] IpAddress from() const noexcept { return IpAddress::from_network_u32(m_header.saddr); }

  /** The destination address. */
  [[nodiscard]] IpAddress to() const noexcept { return IpAddress::from_network_u32(m_header.daddr); }
};

// The wrapper has the struct's layout: the bytes of a packet can be read as one.
static_assert(utils::is_transparent_v<IpHeader, struct iphdr>);

}  // namespace commpass::net
