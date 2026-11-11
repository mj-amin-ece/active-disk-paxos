#pragma once

#include "meta/lambda.h"
#include "meta/payload_tag.h"
#include "runtime/actions/ack.h"
#include "runtime/actions/quorum.h"
#include "runtime/actions/receive.h"
#include "runtime/actions/routine.h"
#include "utils/error.h"

#include <cstdint>
#include <fmt/format.h>
#include <string_view>
#include <unordered_map>
#include <vector>

/*
 * The routine table (layer 8, runtime): the routines of an instance keyed by the payload tag, offered a frame by
 * the loop's sink. A frame gets one length check, then the receives, the quorums and the acks of its tag in
 * registration order, through a one-entry cache of the last tag's bucket. A colliding tag is refused on every
 * registration; a frame nobody registered for is counted and dropped.
 */

namespace commpass {

/**
 * The user-space routines of an instance, keyed by the payload tag. A frame is offered to the routines registered
 * for its type, in registration order within each kind (receives, then quorums, then acks), after one length check
 * per frame. The bucket knows its payload's size; a frame shorter than it is dropped and counted before any
 * routine's callable runs. A frame whose tag has no routine is dropped and counted. Two types whose names hash to
 * one tag are refused at registration (`ConfigError`, `payload-tag-collision`), deterministically on every node.
 */
class RoutineTable {
 private:
  struct Bucket {
    std::string_view type_name;   ///< the type the tag was first registered for
    std::size_t payload_size{0};  ///< the gate: sizeof the payload type; 0 for a raw registration, which gates itself
    std::vector<actions::Receive> receives;
    std::vector<actions::Quorum> quorums;
    std::vector<actions::Ack> acks;

    /** An ack re-sends this tag's frames (the re-send owns them), so no routine of the tag may take one. */
    bool has_ack{false};
  };

  std::unordered_map<std::uint16_t, Bucket> m_buckets;
  std::uint64_t m_dropped_unknown_tag{0};
  std::uint64_t m_dropped_short{0};

  /** The last dispatched tag's bucket (null until the first frame): the one-entry cache of execute(). */
  Bucket *m_last_bucket{nullptr};
  std::uint16_t m_last_tag{0};

  template<typename Payload>
  Bucket &bucket() {
    Bucket &entry = raw_bucket(meta::tag_of<Payload>(), meta::type_name<Payload>());
    entry.payload_size = sizeof(Payload);
    return entry;
  }

  Bucket &raw_bucket(std::uint16_t tag, std::string_view owner) {
    auto [it, inserted] = m_buckets.try_emplace(tag);
    if (inserted) {
      it->second.type_name = owner;
    } else if (it->second.type_name != owner) {
      throw ConfigError(
          ErrorCode::PAYLOAD_TAG_COLLISION,
          fmt::format("payload types {} and {} share the tag {:#06x}: specialise meta::payload_tag for one of them",
                      it->second.type_name, owner, tag));
    }
    return it->second;
  }

 public:
  RoutineTable() = default;
  ~RoutineTable() = default;

  /**
   * Register a receive for the frames of `Payload`: `args` are the condition and the update, as `actions::Receive`
   * takes them. \throws `ConfigError` (`payload-tag-collision`) when another type holds the tag.
   */
  template<typename Payload, typename... Args>
  void register_receive(Args &&...args) {
    bucket<Payload>().receives.emplace_back(utils::TypeTag<Payload>{}, std::forward<Args>(args)...);
  }

  /**
   * Register a receive over the raw frame for one tag (library-internal): the register engine dispatches on its own
   * header's kind field after the tag has selected its frames.
   *
   * \param tag the payload tag the routine is registered for.
   * \param owner the type's name, for the collision message.
   * \param condition the condition over the raw frame.
   * \param update the update over the raw frame.
   * \throws `ConfigError` (`payload-tag-collision`) when another type holds the tag.
   */
  void register_receive_raw(std::uint16_t tag, std::string_view owner, meta::ConditionLambda<net::Frame<>> condition,
                            meta::UpdateLambda<net::Frame<>> update) {
    raw_bucket(tag, owner).receives.emplace_back(std::move(condition), std::move(update));
  }

  /**
   * Claim `tag` for `owner` without a user-space routine: what the kernel-side registrations do, so that a colliding
   * tag is refused on every registration, the kernel-side forms included.
   * \throws `ConfigError` (`payload-tag-collision`) when another type holds the tag.
   */
  void claim(std::uint16_t tag, std::string_view owner) { (void) raw_bucket(tag, owner); }

  /**
   * Register a quorum for the frames of `Payload`: `args` as `actions::Quorum` takes them.
   * \throws `ConfigError` (`payload-tag-collision`) when another type holds the tag.
   * \see register_receive
   */
  template<typename Payload, typename... Args>
  void register_quorum(Args &&...args) {
    bucket<Payload>().quorums.emplace_back(utils::TypeTag<Payload>{}, std::forward<Args>(args)...);
  }

  /**
   * Register an ack for the frames of `Payload`: `args` as `actions::Ack` takes them.
   * \throws `ConfigError` (`payload-tag-collision`) when another type holds the tag.
   * \see register_receive
   */
  template<typename Payload, typename... Args>
  void register_ack(Args &&...args) {
    Bucket &entry = bucket<Payload>();
    entry.acks.emplace_back(utils::TypeTag<Payload>{}, std::forward<Args>(args)...);
    entry.has_ack = true;
  }

  /**
   * Offer `frame` to the routines of its tag. The bucket is the last frame's, cached, or looked up; one length check
   * against its payload size follows; then every receive, every quorum and every ack in registration order. A frame
   * of an unknown tag or shorter than its payload is counted and dropped before any routine runs.
   */
  void execute(net::Frame<> &frame) {
    const std::uint16_t tag = frame.tag();

    // The bucket of the last frame's tag is remembered: a program that exchanges one type (a ping-pong, a replica's
    // requests) skips the hash lookup on every frame. The map's nodes never move, so the pointer holds.
    Bucket *bucket = m_last_tag == tag ? m_last_bucket : nullptr;
    if (bucket == nullptr) {
      const auto it = m_buckets.find(tag);
      if (it == m_buckets.end()) [[unlikely]] {
        ++m_dropped_unknown_tag;
        return;
      }
      bucket = &it->second;
      m_last_bucket = bucket;
      m_last_tag = tag;
    }

    // One length check per frame, before any routine: a backend hands out exactly the bytes that arrived, and
    // `get<Payload>()` on fewer than sizeof(Payload) would throw out of the loop.
    if (frame.packet().size() < frame.packet().header_bytes() + bucket->payload_size) [[unlikely]] {
      ++m_dropped_short;
      return;
    }

    // The ack's re-send owns the frame, so a receive of the tag cannot take it. One branch per frame.
    if (bucket->has_ack) {
      frame.forbid_take();
    }
    for (auto &receive : bucket->receives) {
      receive.execute(frame);
    }
    for (auto &quorum : bucket->quorums) {
      quorum.execute(frame);
    }
    for (auto &ack : bucket->acks) {
      ack.execute(frame);
    }
  }

  /** Frames whose tag had no routine and no claim: a type nobody registered, or another protocol's traffic. A
   * kernel-side type's frames that reach user space are not counted, the claim holds their tag. */
  [[nodiscard]] std::uint64_t dropped_unknown_tag() const noexcept { return m_dropped_unknown_tag; }

  /** Frames of a registered tag shorter than the tag's payload, dropped by the gate. */
  [[nodiscard]] std::uint64_t dropped_short() const noexcept { return m_dropped_short; }

  /** Quorum rounds a greater key displaced before they fired, summed over every quorum of the table. */
  [[nodiscard]] std::uint64_t quorum_evictions() const noexcept {
    std::uint64_t sum = 0;
    for (const auto &[tag, bucket] : m_buckets) {
      for (const actions::Quorum &quorum : bucket.quorums) {
        sum += quorum.evictions();
      }
    }
    return sum;
  }

  /** Quorum votes whose key was below their entry's (a displaced round's), dropped, summed over every quorum of the
   * table. */
  [[nodiscard]] std::uint64_t quorum_late_votes() const noexcept {
    std::uint64_t sum = 0;
    for (const auto &[tag, bucket] : m_buckets) {
      for (const actions::Quorum &quorum : bucket.quorums) {
        sum += quorum.late_votes();
      }
    }
    return sum;
  }
};

}  // namespace commpass
