#pragma once
#include <cstddef>

/*
 * Function templates written with an `auto` parameter, documented and not.
 * The library of clang 18 attaches no doc comment to one: the check then reads the text above the declaration.
 */

namespace fixture {

/** The number of values in `values`. */
inline std::size_t count_of(const auto &values) {
  std::size_t count = 0;
  for (const auto &value : values) {
    (void) value;
    ++count;
  }
  return count;
}

inline std::size_t undocumented_count_of(const auto &values) {
  std::size_t count = 0;
  for (const auto &value : values) {
    (void) value;
    ++count;
  }
  return count;
}

/** A documented class. */
class Holder {
 public:
  /**
   * Takes every value of `values`.
   * \param values the values to take
   */
  [[nodiscard]] static std::size_t take(const auto &values) { return count_of(values); }

  [[nodiscard]] static std::size_t take_undocumented(const auto &values) { return count_of(values); }
};

}  // namespace fixture
