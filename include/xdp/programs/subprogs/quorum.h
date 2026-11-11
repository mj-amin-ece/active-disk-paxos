#pragma once
#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/update.h"
#include "system/cluster.h"
#include "xdp/programs/subprogram.h"

#include <cstddef>
#include <cstdint>

/*
 * The quorum routine's program (layer 6, xdp): the kernel-side `quorum_kernel`. One entry per round key in a map of
 * rounds, one vote bit per sender position. The updates run once per round, on the frame that brings its tally to
 * `min_quorum`. Generated per registration; the map is mmapped for the handle's `reset()` and `tally()`.
 */

namespace commpass::xdp {

/**
 * The quorum routine's program: a receive whose updates run once per round, on the matching frame of the round's
 * `min_quorum`-th distinct sender. Implemented at the XDP hook with a map of rounds, each a key, two flags, a tally and
 * one bit per cluster position (`snippets::quorum_round_declaration`). A frame's round is the key expression over its
 * payload (0 for the one-round form). The entry a key takes is `key % rounds`: a greater key claims it, a smaller key
 * is late. The program drops every matching frame but the firing one, which runs the updates and passes. User space
 * reaches the rounds through the map's mmap (`reset_rounds`, `tally`): what `QuorumHandle` offers.
 */
class Quorum : public SubProgram {
 private:
  std::size_t m_rounds;

  /** `snippets::quorum_round_bytes(cluster.size())`: a mmapable array stores a value at round_up(value_size, 8). */
  std::size_t m_stride;
  void *m_mapping{nullptr};
  std::size_t m_mapping_bytes{0};

  /**
   * Map the quorum map on first use, after the registration attached the program, which loads the object.
   * \throws `EnvironmentError` (`xdp-setup`) when the object has no quorum map, it is not loaded, or the mmap is
   * refused.
   */
  void ensure_mapped();

  /** Refuses a shape no round can fire in, before any code is generated. \throws `LogicError` (`bad-argument`) when
   * `min_quorum` or `rounds` is 0. \return `min_quorum`. */
  static std::size_t checked_shape(std::size_t min_quorum, std::size_t rounds);

  /**
   * Validate the key against the payload and the state, like the condition.
   * \throws `ConfigError` (`dsl-field`) when the key names a member of another type, or one past the payload or the
   * state.
   * \return a copy of `key`.
   */
  static meta::Expression checked_key(const meta::Expression &key, std::uint16_t tag, std::size_t packet_size,
                                      std::size_t state_size);

 public:
  /** Generate the program's C source: a public seam so a test can read what is generated. */
  [[nodiscard]] static gen::CodeBuilder generate_code(int state_fd, system::Cluster &cluster, std::uint16_t tag,
                                                      std::size_t min_quorum, std::size_t packet_size,
                                                      std::size_t state_size, const meta::Condition &condition,
                                                      const meta::Updates &updates, const meta::Expression &key,
                                                      std::size_t rounds);

  /**
   * Builds the quorum routine's program: validates the shape, the condition, the updates and the key, then generates
   * the source and compiles it.
   *
   * \param state_fd the state map's descriptor (the facade offloads the state the routine names); -1 when the routine
   * reads no state.
   * \param cluster the cluster: its positions size a round's bitmap, its remotes are the voters, and its local port is
   * the frame filter's.
   * \param tag the payload type's tag (`meta::tag_of<P>()`): the routine sees the frames of its type only.
   * \param min_quorum the distinct senders at which a round fires (at least 1).
   * \param packet_size the payload's size in bytes: a shorter frame passes untouched.
   * \param state_size the state's size in bytes; 0 when the routine reads no state.
   * \param condition checked before the vote is counted.
   * \param updates run once per round, on the firing frame.
   * \param key the round a frame belongs to, an expression over its payload (or the state); `meta::Expression("0")` for
   * the one-round form.
   * \param rounds the entries of the rounds table (at least 1); a key's entry is `key % rounds`. The voters are the
   * sender positions the frame headers carry, so two processes on one host are two voters.
   * \throws `LogicError` (`bad-argument`) when `min_quorum` or `rounds` is 0.
   * \throws `ConfigError` (`dsl-field`) when the condition, an update or the key names a member of another type, or
   * one past the payload or the state.
   */
  explicit Quorum(int state_fd, system::Cluster &cluster, std::uint16_t tag, std::size_t min_quorum,
                  std::size_t packet_size, std::size_t state_size, const meta::Condition &condition,
                  const meta::Updates &updates, const meta::Expression &key, std::size_t rounds);
  Quorum(const Quorum &) = delete;
  Quorum &operator=(const Quorum &) = delete;
  Quorum(Quorum &&) = delete;
  Quorum &operator=(Quorum &&) = delete;

  /** Unmaps the rounds; the program and its map go with the base. */
  ~Quorum() override;

  /** Every round forgotten (zeroed through the mapping): the one-round form's next round. A frame mid-vote lands in a
   * zeroed round, which the next frame claims afresh. */
  void reset_rounds();

  /** The tally of the round `key` names when its entry holds `key` and is open, 0 otherwise. */
  [[nodiscard]] std::uint8_t tally(std::uint64_t key);
};
}  // namespace commpass::xdp
