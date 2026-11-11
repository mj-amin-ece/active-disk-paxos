#pragma once

#include <cstddef>
#include <cstdint>

/*
 * The kernel-side quorum's handle (layer 6, xdp): what `Commpass::quorum_kernel` returns. A value naming one quorum
 * program by its dispatcher slot and the slot's generation. Through it a program resets the rounds (the one-round
 * form's next round), reads a round's tally, both over the mmap of the rounds map, and removes the quorum. The
 * program (`programs/subprogs/quorum.h`) owns the map; the dispatcher owns the program.
 */

namespace commpass::xdp {

class Dispatcher;
class Quorum;

/**
 * A kernel-side quorum, by value: what `Commpass::quorum_kernel` returns. The program it names lives as long as the
 * instance's dispatcher unless `remove()` detaches it; a handle must not outlive its `Commpass`. `reset()` forgets
 * every round, so the one-round form fires again on its next `min_quorum` distinct senders; `tally(key)` reads the
 * round `key` names (0 for the one-round form). The reset is a clear of the rounds map while the XDP program may be
 * writing a vote into it. A vote that lands during the clear is lost, and its sender's next vote opens the round (the
 * program's view of the race is in `xdp::Quorum`). A default-constructed handle names no quorum, and a removed
 * quorum's handle no longer does (the slot's generation moved on). Every operation then throws `LogicError`
 * (`stale-quorum-handle`); `valid()` says so without one.
 */
class QuorumHandle {
 public:
  QuorumHandle() = default;

  /** The handle of the quorum in `slot` of `dispatcher`, whose generation is `generation` now (what the XDP offload
   * builds). */
  QuorumHandle(Dispatcher &dispatcher, std::size_t slot, std::uint64_t generation) noexcept
      : m_dispatcher(&dispatcher), m_slot(slot), m_generation(generation) {}

  /** Every round forgotten: the next matching frames open rounds afresh.
   * \throws `LogicError` (`stale-quorum-handle`) when the handle names no installed quorum. */
  void reset();

  /** The tally of the round `key` names (0 when no open round holds `key`).
   * \throws `LogicError` (`stale-quorum-handle`) when the handle names no installed quorum. */
  [[nodiscard]] std::uint8_t tally(std::uint64_t key = 0) const;

  /** Detach the quorum's program and free its dispatcher slot; the handle is stale from then on.
   * \throws `LogicError` (`stale-quorum-handle`) when the handle names no installed quorum. */
  void remove();

  /** Whether this handle names an installed quorum (false for a default-constructed handle, and once the quorum was
   * removed). */
  [[nodiscard]] bool valid() const noexcept;

  /** The dispatcher slot the quorum holds (meaningful while `valid()`). */
  [[nodiscard]] std::size_t slot() const noexcept { return m_slot; }

 private:
  /** The program, after the validity check.
   * \throws `LogicError` (`stale-quorum-handle`) when the handle names no installed quorum. */
  [[nodiscard]] Quorum &quorum() const;

  Dispatcher *m_dispatcher{nullptr};
  std::size_t m_slot{0};
  std::uint64_t m_generation{0};
};

}  // namespace commpass::xdp
