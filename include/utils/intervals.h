#pragma once

#include <algorithm>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <vector>

/*
 * Core lists as the kernel writes them (layer 1, utils): "0-3,8,10-11" to and from a list of values, and the
 * complement of a list in a range. The CPU placement (`system/cpu/`) reads `isolcpus` and the cgroups' cpusets
 * through these and writes its own cpusets with them.
 */

namespace commpass::utils {

/**
 * The values of `interval` as the kernel's list syntax: runs of consecutive values as "a-b", single values alone,
 * comma-separated ("0-3,8,10-11"). Sorted first unless `sort_values` is false (the input is then expected sorted).
 */
[[nodiscard]] inline std::string interval_to_string(std::ranges::range auto &interval, bool sort_values = true) {
  using value_type = std::ranges::range_value_t<decltype(interval)>;
  std::vector<value_type> sorted(std::ranges::begin(interval), std::ranges::end(interval));
  if (sort_values) {
    std::ranges::sort(sorted);
  }

  std::ostringstream out;
  auto it = sorted.begin();
  while (it != sorted.end()) {
    const auto start = *it;
    auto end = start;
    ++it;
    while (it != sorted.end() && *it == end + 1) {
      end = *it;
      ++it;
    }
    if (start == end) {
      out << start;
    } else {
      out << start << "-" << end;
    }
    if (it != sorted.end()) {
      out << ",";
    }
  }

  return out.str();
}

/**
 * The values a kernel list names ("0-3,8,10-11" gives 0 1 2 3 8 10 11), in the list's order; an empty string is
 * an empty list. A token that is not a number, or one past `int`, throws what `std::stoi` throws
 * (`std::invalid_argument`, `std::out_of_range`).
 */
[[nodiscard]] inline std::vector<int> string_to_interval(const std::string &text) {
  std::vector<int> interval;
  if (text.empty()) {
    return interval;
  }

  std::istringstream list(text);
  std::string item;
  while (std::getline(list, item, ',')) {
    std::istringstream range(item);
    std::string bound;
    std::optional<int> first;
    while (std::getline(range, bound, '-')) {
      const int value = std::stoi(bound);
      if (first.has_value()) {
        for (int i = first.value(); i <= value; i++) {
          interval.push_back(i);
        }
        first.reset();
      } else {
        first = value;
      }
    }
    if (first.has_value()) {
      interval.push_back(first.value());
    }
  }
  return interval;
}

/**
 * The values of `[lowest, highest]` that `interval` (sorted ascending) does not contain: the cores left to the
 * system once the isolated ones are taken out, for one.
 */
template<typename Container, typename T = std::ranges::range_value_t<Container>>
  requires std::ranges::range<Container>
[[nodiscard]] inline Container invert_interval(const Container &interval, T lowest, T highest) {
  Container inverted;
  // The last value seen, none before the first. No sentinel below `lowest`: `lowest - 1` wraps for an unsigned T,
  // and an empty interval from 0 would then invert to nothing instead of the whole range.
  std::optional<T> previous;
  for (const T value : interval) {
    for (T i = previous ? *previous + 1 : lowest; i < value; ++i) {
      inverted.push_back(i);
    }
    previous = value;
  }
  for (T i = previous ? *previous + 1 : lowest; i <= highest; ++i) {
    inverted.push_back(i);
  }
  return inverted;
}

/** The complement of a kernel list within `[lowest, highest]`, as a kernel list. */
[[nodiscard]] inline std::string invert_interval(const std::string &text, int lowest, int highest) {
  auto interval = invert_interval(string_to_interval(text), lowest, highest);
  return interval_to_string(interval);
}

}  // namespace commpass::utils
