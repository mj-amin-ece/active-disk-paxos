#pragma once

#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/receive_action.h"
#include "meta/update.h"
#include "utils/error.h"
#include "xdp/quorum_handle.h"

#include <cstddef>
#include <cstdint>

/*
 * The offload seam (layer 7, backends): a kernel-side routine as the facade hands it over, the capability a backend
 * offers to take one, and the handle it comes back as. A routine, once the facade has checked it, is its kind, its
 * payload, its state's map, its condition and updates and the parameters of its kind. The XDP dispatcher is the
 * first implementation (`backends/xdp_offload.h`), lent by the UDP and AF_XDP backends from `Backend::offload()`
 * and held by the facade on a single node. A backend without one returns null, and the facade's `*_kernel` routines
 * then throw `ConfigError` (`plane-unsupported`).
 */

namespace commpass::backends {

/**
 * A kernel-side routine as the facade hands it to the backend: the description, not C. An implementation does
 * what it likes with the trees (the XDP one generates and compiles); the state is the map's descriptor and size.
 */
struct RoutineSpec {
  /** `ack_kernel` is a RECEIVE whose action is `ReceiveAction::RETX`, as the facade spells it. */
  enum class Kind : std::uint8_t { RECEIVE, QUORUM, TIMEOUT };
  Kind kind;
  std::uint16_t tag;                    ///< the payload type's tag (the frame header's)
  std::size_t packet_bytes;             ///< the payload's size
  int state_fd;                         ///< the state's map, -1 when the routine reads no state
  std::size_t state_bytes;              ///< the state's size, 0 when none
  const meta::Condition *condition;     ///< never null
  const meta::Updates *updates;         ///< never null; a TIMEOUT's packet updates
  meta::ReceiveAction action;           ///< RECEIVE, TIMEOUT
  std::size_t min_quorum;               ///< QUORUM
  const meta::Expression *key;          ///< QUORUM: the round's key (the one-round form's "0")
  std::size_t rounds;                   ///< QUORUM
  std::uint64_t timeout_ns;             ///< TIMEOUT
  const meta::Updates *expiry_updates;  ///< TIMEOUT
};

class Offload;

/**
 * A value naming an installed routine, as `xdp::QuorumHandle` names a quorum: copyable; a default-constructed one
 * names nothing. The routine lives for the instance's life unless removed: the handle does not own it, so a caller
 * that discards it keeps the routine. The slot's generation tells a stale handle from a live one. The handle points
 * into the instance's offload: it must not outlive its `Commpass`, as a `QuorumHandle` must not.
 */
class OffloadHandle {
 public:
  OffloadHandle() = default;

  /** The handle of the routine in `slot` of `offload`, whose generation is `generation` now. */
  OffloadHandle(Offload &offload, std::size_t slot, std::uint64_t generation) noexcept
      : m_offload(&offload), m_slot(slot), m_generation(generation) {}

  /**
   * Detach the routine and free its slot for the next registration.
   * \throws `LogicError` (`stale-offload-handle`) when the handle names nothing or the routine was removed.
   */
  void remove();

  /** Whether this handle names a routine still installed (false for a default-constructed or removed one). */
  [[nodiscard]] bool names_routine() const noexcept;

  /** The dispatcher slot the routine holds (meaningful while `names_routine()`). */
  [[nodiscard]] std::size_t slot() const noexcept { return m_slot; }

  /** The slot's generation when the routine was installed. */
  [[nodiscard]] std::uint64_t generation() const noexcept { return m_generation; }

 private:
  Offload *m_offload{nullptr};
  std::size_t m_slot{0};
  std::uint64_t m_generation{0};
};

/**
 * The offload capability: a backend that can run a routine's condition and updates off the host takes a
 * `RoutineSpec` and returns a handle. The XDP dispatcher is the one implementation. `accepts` answers for the whole
 * routine: an offload takes all of it or none. `install` generates, compiles and attaches; `remove` undoes it.
 */
class Offload {
 public:
  virtual ~Offload() = default;

  /** Whether this offload can take `spec` at all. An implementation may refuse a state past its map, or a kind its
   * attach mode excludes. */
  [[nodiscard]] virtual bool accepts(const RoutineSpec &spec) const noexcept = 0;

  /**
   * Install a RECEIVE or TIMEOUT routine.
   * \throws `ConfigError` (`plane-unsupported`) when `accepts` is false; the message names the kind.
   * The compiler's or the verifier's error propagates otherwise.
   */
  virtual OffloadHandle install(const RoutineSpec &spec) = 0;

  /** Install a QUORUM routine: the handle `Commpass::quorum_kernel` returns (the dispatcher's type).
   * \throws `ConfigError` (`plane-unsupported`) when `accepts` is false, as `install`. */
  virtual xdp::QuorumHandle install_quorum(const RoutineSpec &spec) = 0;

  /** \see OffloadHandle::remove */
  virtual void remove(const OffloadHandle &handle) = 0;

  /** Whether `handle` names a routine still installed here. */
  [[nodiscard]] virtual bool names(const OffloadHandle &handle) const noexcept = 0;
};

inline void OffloadHandle::remove() {
  if (!names_routine()) {
    throw LogicError(
        ErrorCode::STALE_OFFLOAD_HANDLE,
        "offload handle: the handle names no installed kernel-side routine (default-constructed, or the routine was removed)");
  }
  m_offload->remove(*this);
}

inline bool OffloadHandle::names_routine() const noexcept {
  return m_offload != nullptr && m_offload->names(*this);
}

}  // namespace commpass::backends
