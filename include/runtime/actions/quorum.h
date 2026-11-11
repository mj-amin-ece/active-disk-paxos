#pragma once

#include "runtime/actions/routine.h"
#include "system/cluster.h"
#include "utils/error.h"
#include "utils/logger.h"
#include "utils/types.h"

#include <cstdint>
#include <functional>
#include <vector>

/*
 * The quorum routine (layer 8, runtime): a receive that tallies the distinct senders whose frame met its condition,
 * one tally per round. It runs its update once per round, on the frame of the `min_quorum`-th distinct sender: the
 * `quorum` of the programming model. A round is selected by a key the registration reads from the payload (an op
 * number, a view); without a key there is one round, which fires once per registration. The rounds live in a
 * direct-mapped table sized by the registration. Keys increase: a greater key claims the entry an older round holds,
 * a smaller key is a late vote, and both are counted.
 */

namespace commpass::actions {

/**
 * The quorum routine: a matching frame selects its round by the key read from the payload (0 without a key) and adds
 * the sender's position to the round's tally once. The update runs on the frame that brings the tally to
 * `min_quorum`: once per round, never again for that key. The rounds are a direct-mapped table of `rounds` entries, a
 * key's entry `key % rounds`. A frame whose key is greater than its entry's claims the entry; the displaced round is
 * counted in `evictions()` when it had not fired. A frame whose key is smaller is a late vote, counted in
 * `late_votes()` and dropped. A frame for a done round runs nothing. The tally is one bit per cluster position, sized
 * at construction. A sender outside it (a position the cluster did not hold at construction: a remote added later) is
 * dropped: `execute()` runs inside the loop's poll, which has no catch. A threshold the positions cannot meet is a
 * WARNING at registration. Pinned by `ActionsLifetime.TheQuorumFiresOnceOnTheKthDistinctSender` and its five
 * neighbours.
 */
class Quorum : public Routine {
 public:
  /** The rounds a keyed quorum keeps when the registration does not say: a few rounds in flight; a replication window
   * passes its own (the VR example: 4096). */
  static constexpr std::size_t DEFAULT_ROUNDS = 64;

  /** The keyed constructor's tag: how many rounds the table holds. */
  struct Rounds {
    std::size_t count;
  };

  /** The key over the untyped frame: the user's typed callable wrapped like the condition. */
  using KeyLambda = std::function<std::uint64_t(const net::Frame<> &)>;

 private:
  /** One entry of the table: the round it holds and where its tally stands; its voter bits are in `m_voters`. */
  struct Round {
    std::uint64_t key{0};
    bool open{false};
    bool done{false};
    std::size_t tally{0};
  };

  static constexpr std::size_t BITS_PER_WORD = 64;

  std::vector<Round> m_rounds;

  /**
   * The voter bitmap: `m_rounds.size() * m_words_per_round` words of 64 bits, one bit per cluster position per
   * round. The voter at position p of entry e is bit `p % 64` of word `e * m_words_per_round + p / 64`
   * (\see voter_word, voter_bit).
   */
  std::vector<std::uint64_t> m_voters;
  std::size_t m_words_per_round{1};
  std::size_t m_positions{0};
  std::size_t m_min_quorum{0};
  KeyLambda m_key;  ///< null for the one-round form: every frame is round 0
  std::uint64_t m_evictions{0};
  std::uint64_t m_late_votes{0};

  /** The typed key wrapped over the frame, as `Routine` wraps the condition (the callable copied in: it outlives the
   * registration). */
  template<typename Payload, typename KeyFunc>
  static KeyLambda transform_key_func(KeyFunc &&key) {
    return [key = std::forward<KeyFunc>(key)](const net::Frame<> &frame) mutable -> std::uint64_t {
      return key(frame.get<Payload>());
    };
  }

  /**
   * Refuse the shape no constructor takes: no threshold, no rounds.
   * \throws `LogicError` (`bad-argument`) when `min_quorum` or `rounds` is 0.
   */
  static void check_shape(std::size_t min_quorum, std::size_t rounds) {
    if (min_quorum == 0) {
      throw LogicError(ErrorCode::BAD_ARGUMENT, "a quorum's threshold is at least one sender");
    }
    if (rounds == 0) {
      throw LogicError(ErrorCode::BAD_ARGUMENT, "a keyed quorum keeps at least one round");
    }
  }

  /** Warn once, at registration, that a threshold above the cluster's positions never fires. */
  static void warn_unreachable(std::size_t min_quorum, std::size_t positions) {
    if (min_quorum > positions) {
      Logger::get().warning("quorum: a threshold of {} over a cluster of {} positions never fires", min_quorum,
                            positions);
    }
  }

  /** Build the table of `rounds` closed entries over `positions` voter bits each. */
  void init_table(std::size_t rounds, std::size_t positions) {
    m_positions = positions;
    m_words_per_round = (positions + BITS_PER_WORD - 1) / BITS_PER_WORD;
    if (m_words_per_round == 0) {
      m_words_per_round = 1;
    }
    m_rounds.assign(rounds, Round{});
    m_voters.assign(rounds * m_words_per_round, 0);
  }

  [[nodiscard]] std::uint64_t &voter_word(std::size_t entry, std::size_t position) noexcept {
    return m_voters[(entry * m_words_per_round) + (position / BITS_PER_WORD)];
  }

  /** The bit of `position` within its voter word: the position modulo the word's width. */
  [[nodiscard]] static std::uint64_t voter_bit(std::size_t position) noexcept {
    return std::uint64_t{1} << (position % BITS_PER_WORD);
  }

  void clear_voters(std::size_t entry) noexcept {
    for (std::size_t word = 0; word < m_words_per_round; ++word) {
      m_voters[(entry * m_words_per_round) + word] = 0;
    }
  }

 public:
  /**
   * The one-round form: `min_quorum` distinct senders over `cluster`'s positions fire the update once per
   * registration; `args` are the routine's condition and update.
   * \throws `LogicError` (`bad-argument`) when `min_quorum` is 0.
   */
  template<typename Payload, typename... Args>
  explicit Quorum(utils::TypeTag<Payload> tag, std::size_t min_quorum, const system::Cluster &cluster, Args &&...args)
      : Routine(tag, std::forward<Args>(args)...), m_min_quorum(min_quorum) {
    check_shape(min_quorum, 1);
    warn_unreachable(min_quorum, cluster.size());
    init_table(1, cluster.size());
  }

  /**
   * The keyed form: `rounds.count` rounds, `key(payload)` selecting a frame's round, `min_quorum` distinct senders
   * firing a round once; `args` are the routine's condition and update.
   * \throws `LogicError` (`bad-argument`) when `min_quorum` or `rounds.count` is 0.
   */
  template<typename Payload, typename KeyFunc, typename... Args>
  explicit Quorum(utils::TypeTag<Payload> tag, std::size_t min_quorum, const system::Cluster &cluster, Rounds rounds,
                  KeyFunc &&key, Args &&...args)
      : Routine(tag, std::forward<Args>(args)...), m_min_quorum(min_quorum),
        m_key(transform_key_func<Payload>(std::forward<KeyFunc>(key))) {
    check_shape(min_quorum, rounds.count);
    warn_unreachable(min_quorum, cluster.size());
    init_table(rounds.count, cluster.size());
  }

  /**
   * Offer a frame: the condition, the sender's position, the round its key names (claimed, late or current), the
   * vote. The update runs on the frame that makes the round's tally `min_quorum`.
   */
  void execute(net::Frame<> &frame) {
    if (!run_condition(frame)) {
      return;
    }
    const net::Position position = frame.sender();
    if (!position.known() || position.index() >= m_positions) {
      return;  // a sender without a slot in the tally: dropped, never thrown (the loop's poll has no catch)
    }

    // The round the key names. Its entry is free or holds an older round (claimed), a newer one (the vote is late),
    // or this round.
    const std::uint64_t key = m_key ? m_key(frame) : 0;
    const auto entry = static_cast<std::size_t>(key % m_rounds.size());
    Round &round = m_rounds[entry];
    if (!round.open || round.key < key) {
      // A greater key claims the entry; a round displaced before it fired is an eviction.
      if (round.open && !round.done) {
        ++m_evictions;
      }
      round = Round{.key = key, .open = true};
      clear_voters(entry);
    } else if (round.key > key) {
      ++m_late_votes;  // a vote for a round a greater key has displaced
      return;
    }

    // The vote: one per sender, and the update on the vote that fills the quorum.
    std::uint64_t &word = voter_word(entry, position.index());
    const std::uint64_t bit = voter_bit(position.index());
    if (round.done || (word & bit) != 0) {
      return;  // the round fired, or this sender voted already
    }
    word |= bit;
    if (++round.tally == m_min_quorum) {
      round.done = true;
      run_updates(frame);
    }
  }

  /** Rounds a greater key displaced before they fired. */
  [[nodiscard]] std::uint64_t evictions() const noexcept { return m_evictions; }

  /** Frames whose key was below their entry's: votes for a displaced round, dropped. */
  [[nodiscard]] std::uint64_t late_votes() const noexcept { return m_late_votes; }
};

static_assert(IsRoutine<Quorum>);

}  // namespace commpass::actions
