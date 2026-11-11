#pragma once

#include "net/position.h"
#include "utils/error.h"

#include <cstddef>
#include <cstdint>
#include <functional>

/*
 * The one-sided plane's interface (layer 7, backends): the atomic words a backend exposes per node, the posts that
 * return the landing slot each operation owns, and the completion handler. The posts are READ, CAS and WRITE; the
 * handler is what the backend's drain delivers to. The register engine (layer 8) drives it through
 * `Backend::one_sided()` without naming a backend; `rdma/backend.h` implements it.
 */

namespace commpass::backends {

/**
 * The one-sided plane a backend may offer (RDMA does): a plane of 8-byte atomic words per node, posts that return
 * the landing slot the operation owns, and a completion handler. The backend's one drain delivers to the handler.
 * The register engine obtains it with `Backend::one_sided()` and never names a backend. A target equal to the
 * cluster's own position reaches this node's words through the loopback queue pair.
 */
class OneSided {
 public:
  /** The three one-sided operations, as a completion names the one it belongs to. */
  enum class Op : std::uint8_t { READ, CAS, WRITE };

  /** What the completion handler receives: the landing slot the operation owned, which operation, whether the device
   * reported success. */
  struct Completion {
    std::uint16_t slot;
    Op op;
    bool ok;
  };

  virtual ~OneSided() = default;

  /** Whether the device offers atomics at all (the plane exists). */
  [[nodiscard]] virtual bool supported() const noexcept = 0;

  /** The local plane's size in words. */
  [[nodiscard]] virtual std::size_t words() const = 0;

  /** A peer's advertised plane; 0 when it cannot serve atomics.
   * \throws `LogicError` (`unknown-position`) when the plane does not know `target`. */
  [[nodiscard]] virtual std::size_t remote_words(net::Position target) const = 0;

  /**
   * Post a READ of `word` on `target`'s plane. The completion carries the returned slot and `Op::READ`; on success the
   * slot holds the word read (\see landing_word).
   * \return the landing slot.
   * \throws `LogicError` (`landing-ring-exhausted`) when the target already holds ATOMIC_SLOTS_PER_TARGET unreaped
   * operations.
   * \throws `LogicError` (`unknown-position`) when the plane does not know the target.
   * \throws `LogicError` (`out-of-range`) when `word` is outside the target's plane, or the target's position is past
   * the landing rings.
   * \throws `ConfigError` (`plane-unsupported`) when the device has no atomics.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  virtual std::uint16_t post_read(net::Position target, std::size_t word) = 0;

  /**
   * Post a compare-and-swap on `word` of `target`'s plane: the target's NIC stores `swap` when the word holds
   * `compare`. The completion carries the returned slot and `Op::CAS`. On success the slot holds the value the target
   * found: `compare` when the swap happened, anything else when it did not.
   * \return the landing slot.
   * \throws `LogicError` (`landing-ring-exhausted`) when the target already holds ATOMIC_SLOTS_PER_TARGET unreaped
   * operations.
   * \throws `LogicError` (`unknown-position`) when the plane does not know the target.
   * \throws `LogicError` (`out-of-range`) when `word` is outside the target's plane, or the target's position is past
   * the landing rings.
   * \throws `ConfigError` (`plane-unsupported`) when the device has no atomics.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  virtual std::uint16_t post_cas(net::Position target, std::size_t word, std::uint64_t compare, std::uint64_t swap) = 0;

  /**
   * Post a WRITE of `value` into `word` of `target`'s plane. The value is staged in the returned slot, which the
   * device sends from. The completion carries the slot and `Op::WRITE`; the slot holds what this node staged, not a
   * result.
   * \return the landing slot.
   * \throws `LogicError` (`landing-ring-exhausted`) when the target already holds ATOMIC_SLOTS_PER_TARGET unreaped
   * operations.
   * \throws `LogicError` (`unknown-position`) when the plane does not know the target.
   * \throws `LogicError` (`out-of-range`) when `word` is outside the target's plane, or the target's position is past
   * the landing rings.
   * \throws `ConfigError` (`plane-unsupported`) when the device has no atomics.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  virtual std::uint16_t post_write(net::Position target, std::size_t word, std::uint64_t value) = 0;

  /** The landing word of a completed READ or CAS (a WRITE's holds what this node staged).
   * \throws `LogicError` (`out-of-range`) when `slot` is outside the plane. */
  [[nodiscard]] virtual std::uint64_t landing_word(std::uint16_t slot) const = 0;

  /* The blocking conveniences: the post and a wait for its own completion. */

  /**
   * Reads one 64-bit word of a peer's atomic plane with a one-sided operation (the remote CPU is not involved); blocks
   * until the value has landed.
   * \param target The position of the peer to read from (this node's own reaches its words through the loopback pair).
   * \param word The word index in the peer's plane, `< remote_words(target)`.
   * \throws `EnvironmentError` (`peer-unreachable`) when the operation fails.
   * \throws `LogicError` (`nested-wait`) when called from inside the completion handler.
   */
  [[nodiscard]] virtual std::uint64_t read_word(net::Position target, std::size_t word) = 0;

  /**
   * Writes one 64-bit word of a peer's atomic plane with a one-sided operation; blocks until acknowledged. An ordinary
   * RDMA WRITE, the unconditional counterpart of `cas_word`, atomic against readers because one naturally aligned
   * 8-byte write is indivisible on the wire.
   * \throws `EnvironmentError` (`peer-unreachable`) when the operation fails, as `read_word`.
   * \throws `LogicError` (`nested-wait`) when called from inside the completion handler, as `read_word`.
   */
  virtual void write_word(net::Position target, std::size_t word, std::uint64_t value) = 0;

  /**
   * Compares and swaps one 64-bit word of a peer's atomic plane: the remote NIC compares and conditionally stores;
   * blocks until the responder answered. The primitive behind one-sided register protocols (CAS-ABD).
   * \return the value the responder found: `== compare` means the swap happened, anything else what to retry against
   * \throws `EnvironmentError` (`peer-unreachable`) when the operation fails, as `read_word`.
   * \throws `LogicError` (`nested-wait`) when called from inside the completion handler, as `read_word`.
   */
  [[nodiscard]] virtual std::uint64_t cas_word(net::Position target, std::size_t word, std::uint64_t compare,
                                               std::uint64_t swap) = 0;

  /**
   * Install the handler the backend's completion drain delivers to. It runs once per live one-sided completion, from
   * `Backend::poll` (the loop thread) or from a blocking convenience's wait, before the slot is freed (the landing
   * word is still this operation's). A completion of a slot a blocking convenience awaits (`read_word`, `write_word`,
   * `cas_word`) never reaches it. It must not throw. It may post; it must not block. A blocking verb or
   * `RemoteMemory::read` from inside it is `LogicError` (`nested-wait`), since the handler may be running inside
   * another verb's wait and the backend has one await state. A later call replaces the handler; an empty function
   * uninstalls it (completions are then freed unreported).
   */
  virtual void set_completion_handler(std::function<void(const Completion &)> handler) = 0;
};

}  // namespace commpass::backends
