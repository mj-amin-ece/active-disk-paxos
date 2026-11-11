#pragma once

#include "backends/rdma/context/base_context.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <cstdint>
#include <string>
#include <vector>

/*
 * The landing ring (layer 7, backends/rdma): the bookkeeping of the one-sided plane's landing words. Which slot a
 * new operation towards a target may land in, and which operation a completion naming a slot belongs to. The
 * generation stamped into the work request id tells the operations apart. Pure bookkeeping, no verbs; `backend.cpp`
 * acquires a ticket per post and inspects and releases at each completion; a unit test exercises it directly.
 */

namespace commpass::backends::rdma {

/**
 * Bookkeeping for the one-sided landing ("scratch") words: which slot a new operation may use, and which operation a
 * completion that names a slot belongs to.
 *
 * The second question is the reason this class exists. A landing word is reused, so a slot index alone names a place
 * and not an operation. Every acquisition therefore hands out the slot's generation, which the work request id
 * carries beside the slot, and every release bumps it. A completion whose generation is not the slot's current one
 * belongs to an operation whose slot was released already. It is dropped, so its landing word is never read as the
 * next operation's result.
 *
 * A caller may therefore leave an operation in flight, as a batch that returns at its quorum does. The slot stays
 * taken until the operation's completion is dequeued, and a completion that names a released slot is recognised.
 *
 * Slots are grouped into one ring of `slots_per_target` per target, so concurrent operations towards different
 * targets never contend, and the global slot id is `target * slots_per_target + i`.
 */
class LandingRing {
 public:
  /** What `acquire` hands out: the slot to post into, and its generation. */
  struct Ticket {
    std::uint16_t slot{0};
    std::uint32_t generation{0};
  };

  /** What a completion resolved to. \see complete */
  struct Reaped {
    /**
     * Whether the completion is the one the slot holds. False means the slot was released already, or the completion
     * names no slot of the plane: its landing word is nobody's result and must not be read.
     */
    bool live{false};

    /** The work-request type recorded at `acquire`. Meaningless unless live. */
    WorkRequestID::Type kind{WorkRequestID::ATOMIC_READ};

    /** The target the operation was posted to. Meaningless unless live. */
    std::size_t target{0};

    /** The slot, echoed back for the release path. */
    std::uint16_t slot{0};

    /** The generation presented, echoed back for the release path. */
    std::uint32_t generation{0};
  };

  /**
   * Build one ring of `slots_per_target` slots for each of `targets` targets, every slot free.
   * \param targets how many rings (peers + this node).
   * \param slots_per_target how many concurrent operations one target holds.
   */
  LandingRing(std::size_t targets, std::size_t slots_per_target)
      : m_slots_per_target(slots_per_target), m_slots(targets * slots_per_target) {}

  /** \return how many targets have a ring. */
  [[nodiscard]] std::size_t targets() const { return m_slots.size() / m_slots_per_target; }

  /** \return the ring width: concurrent operations allowed per target. */
  [[nodiscard]] std::size_t slots_per_target() const { return m_slots_per_target; }

  /** \return the total slot count; every valid global slot id is below it. */
  [[nodiscard]] std::size_t slots() const { return m_slots.size(); }

  /** \return whether that global slot holds an unreaped operation. */
  [[nodiscard]] bool in_flight(std::uint16_t slot) const { return slot < m_slots.size() && m_slots[slot].in_flight; }

  /** \return how many of a target's slots hold an unreaped operation. */
  [[nodiscard]] std::size_t in_flight_for(std::size_t target) const {
    std::size_t count = 0;
    for (std::size_t i = target * m_slots_per_target; i < (target + 1) * m_slots_per_target; ++i) {
      count += static_cast<std::size_t>(m_slots.at(i).in_flight);
    }
    return count;
  }

  /**
   * Take a free slot from `target`'s ring for an operation of kind `kind`.
   * \param target the target index, in `[0, targets())`.
   * \param kind the work-request type, recorded so the reaping side learns it from the ring rather than trusting the
   *        completion alone.
   * \return the slot to land in and the generation to stamp into the wr_id.
   * \throws `LogicError` (`out-of-range`) when `target` names no ring.
   * \throws `LogicError` (`landing-ring-exhausted`) when all of that target's slots are in flight.
   */
  Ticket acquire(std::size_t target, WorkRequestID::Type kind) {
    if (target >= targets()) {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "RDMA one-sided landing ring target out of range");
    }

    const std::size_t first = target * m_slots_per_target;
    for (std::size_t slot = first; slot < first + m_slots_per_target; ++slot) {
      Slot &entry = m_slots[slot];
      if (entry.in_flight) {
        continue;
      }
      entry.in_flight = true;
      entry.kind = kind;
      return Ticket{static_cast<std::uint16_t>(slot), entry.generation};
    }

    // Every slot of this target is outstanding. Only this target is affected: the caller may keep posting everywhere
    // else, and a slot is freed as soon as a drain of the backend dequeues its completion.
    throw LogicError(ErrorCode::LANDING_RING_EXHAUSTED, "RDMA one-sided landing ring exhausted for this target");
  }

  /**
   * Identify a completion without freeing its slot: for a consumer that must read the landing word before the slot
   * may be handed out again.
   * \param slot the global slot the completion named.
   * \param generation the generation the completion carried.
   * \return what the slot holds; `live == false` when this completion is not it (a released slot, a stale
   *         generation, or an out-of-range slot).
   */
  [[nodiscard]] Reaped inspect(std::uint16_t slot, std::uint32_t generation) const {
    Reaped out{};
    out.slot = slot;
    out.generation = generation;
    if (slot >= m_slots.size()) {
      // Nothing this backend posts leads here: the slot came out of a wr_id it wrote itself. A completion the device
      // invented is logged and dropped. It is never thrown: the drain that runs this has already dequeued healthy
      // completions beside it.
      Logger::get().error("RDMA one-sided completion names slot {}, outside the {}-slot landing plane; dropped", slot,
                          m_slots.size());
      return out;
    }

    const Slot &entry = m_slots[slot];
    if (!entry.in_flight || entry.generation != generation) {
      // The slot was released, and its generation bumped, before this completion was dequeued. The completion is
      // harmless because it is identifiable.
      Logger::get().debug(
          "RDMA one-sided completion for slot {} generation {} is stale (slot holds generation {}, {}); dropped", slot,
          generation, entry.generation, entry.in_flight ? "in flight" : "free");
      return out;
    }

    out.live = true;
    out.kind = entry.kind;
    out.target = slot / m_slots_per_target;
    return out;
  }

  /**
   * Free a slot an `inspect` just recognised. A no-op for anything else, so a caller may hand back a `Reaped` it did
   * not check.
   * \param reaped what `inspect` returned for this completion.
   */
  void release(const Reaped &reaped) {
    if (reaped.live) {
      release(reaped.slot, reaped.generation);
    }
  }

  /**
   * Free a slot by ticket: for a post that threw, whose slot would otherwise stay in flight for the life of the
   * process. Nothing reached the wire, so no completion will ever free it.
   * \param slot the slot `acquire` handed out.
   * \param generation the generation it handed out with it.
   */
  void release(std::uint16_t slot, std::uint32_t generation) {
    if (slot >= m_slots.size()) {
      return;
    }
    Slot &entry = m_slots[slot];
    if (!entry.in_flight || entry.generation != generation) {
      return;  // already released
    }
    entry.in_flight = false;
    // Bumped on release, so the next acquisition of this slot is a different operation, even to a completion still in
    // flight for the previous one. Never 0: a two-sided request carries 0, and no live ticket may collide with it.
    if (++entry.generation == 0) {
      entry.generation = 1;
    }
  }

  /**
   * Identify a completion and free its slot: `inspect` then `release`, for a reaper that does not read the landing
   * word.
   * \param slot the global slot the completion named.
   * \param generation the generation the completion carried.
   * \return what the slot held. \see inspect
   */
  Reaped complete(std::uint16_t slot, std::uint32_t generation) {
    const Reaped reaped = inspect(slot, generation);
    release(reaped);
    return reaped;
  }

 private:
  struct Slot {
    bool in_flight{false};
    // Starts at 1, so 0 (what every two-sided wr_id carries) is never a live ticket's generation.
    std::uint32_t generation{1};
    WorkRequestID::Type kind{WorkRequestID::ATOMIC_READ};
  };

  std::size_t m_slots_per_target;
  std::vector<Slot> m_slots;
};

}  // namespace commpass::backends::rdma
