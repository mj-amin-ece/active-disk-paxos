#pragma once

#include "backends/backend.h"
#include "backends/registry.h"
#include "commpass.h"
#if COMMPASS_IO_URING
#include "io_uring/register.h"
#endif
#include "system/cpu/isolation.h"
#include "utils/intervals.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

/*
 * The command-line words the multi-node examples share (the programs' layer, above the facade): the backend name,
 * the isolation level, the `name=ip[:port]` peer list and a count. Every parser throws `Usage` with a one-line
 * reason; a program catches it in `main`, prints the reason and its usage line, and returns 1. A program's role is
 * its position in the peer list, so every node must be given the same list in the same order.
 */

/**
 * The parsers of the examples' command lines. A demo that compiled its peers in would run on one cluster only.
 */
namespace examples::args {

/** A command line the parsers refuse: the reason, for `main` to print before its usage line. */
struct Usage : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/**
 * Enters the example backends into the process table: the io_uring backend when the tree was built with liburing
 * (`COMMPASS_IO_URING`), nothing otherwise. The `main` of every multi-node example calls it first, before its first
 * `Commpass::init` seals the table. A second call is a no-op.
 */
inline void register_example_backends() {
#if COMMPASS_IO_URING
  commpass::backends::Registry &table = commpass::backends::Registry::builtin();
  if (!table.find(examples::uring::Backend::NAME).has_value()) {
    examples::uring::register_io_uring(table);
  }
#endif
}

/** A registered name in the command line's spelling: lower-case, with "AF_XDP" written `afxdp`. */
inline std::string backend_word(std::string_view name) {
  if (name == "AF_XDP") {
    return "afxdp";
  }
  std::string word(name);
  std::ranges::transform(word, word.begin(),
                         [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
  return word;
}

/** The command line's word as the table spells the name: upper-case, `afxdp` being "AF_XDP". */
inline std::string backend_name(std::string_view word) {
  if (word == "afxdp") {
    return "AF_XDP";
  }
  std::string name(word);
  std::ranges::transform(name, name.begin(),
                         [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
  return name;
}

/** `auto|<every registered backend's word in the table's order>`: the usage line's alternatives. */
inline std::string backend_words() {
  std::string words = "auto";
  for (const commpass::backends::Entry &entry : commpass::backends::Registry::builtin().entries()) {
    words += '|';
    words += backend_word(entry.name);
  }
  return words;
}

/**
 * Looks the backend word up in the process table, so a plug-in the program registered is a word like any other.
 * `auto` gives nullopt (the library picks). Throws `Usage` naming the registered words on any other word.
 */
inline std::optional<commpass::backends::Kind> parse_backend(std::string_view word) {
  if (word == "auto") {
    return std::nullopt;
  }
  if (const std::optional<commpass::backends::Kind> kind =
          commpass::backends::Registry::builtin().find(backend_name(word));
      kind.has_value()) {
    return kind;
  }
  throw Usage("backend must be " + backend_words() + ", got: " + std::string(word));
}

/** Parses `none|balanced|high` into the isolation level. The empty string is none, which is how an unset FD_ISOLATION
 * reads. Throws `Usage` on any other word. */
inline commpass::system::IsolationLevel parse_isolation(std::string_view word) {
  using commpass::system::IsolationLevel;
  if (word.empty() || word == "none") {
    return IsolationLevel::NONE;
  }
  if (word == "balanced") {
    return IsolationLevel::BALANCED;
  }
  if (word == "high") {
    return IsolationLevel::HIGH_PERFORMANCE;
  }
  throw Usage("isolation must be none|balanced|high, got: " + std::string(word));
}

/** Parses `auto|high|balanced|low` into the power level. The empty string is auto, which is how an unset FD_POWER
 * reads. Throws `Usage` on any other word. */
inline commpass::async::Policy parse_power(std::string_view word) {
  using commpass::async::Policy;
  if (word.empty() || word == "auto") {
    return Policy::AUTO;
  }
  if (word == "high") {
    return Policy::HIGH_THROUGHPUT;
  }
  if (word == "balanced") {
    return Policy::BALANCED;
  }
  if (word == "low") {
    return Policy::LOW_POWER;
  }
  throw Usage("power must be auto|high|balanced|low, got: " + std::string(word));
}

/** Parses a list (`1,2-3`) into the configuration's `cores` or `queues`; `what` names it in the error. The empty
 * string is the empty list (the choice by topology, the backend's queue). Throws `Usage` on a word that is not a
 * list, and on one that names nothing (a range written from its high end, `3-1`). */
inline std::vector<unsigned> parse_list(std::string_view word, std::string_view what) {
  if (word.empty()) {
    return {};
  }

  // A dash joins the two ends of a range. One at the start of the word, after a comma or after another dash is the
  // sign of a negative number. `string_to_interval` cannot say so: it reads that sign as a range with an empty end.
  for (std::size_t at = 0; at < word.size(); ++at) {
    if (word[at] == '-' && (at == 0 || word[at - 1] == ',' || word[at - 1] == '-')) {
      throw Usage(std::string(what) + " must be a list of non-negative numbers, got: " + std::string(word));
    }
  }

  std::vector<unsigned> items;
  try {
    for (const int item : commpass::utils::string_to_interval(std::string(word))) {
      items.push_back(static_cast<unsigned>(item));  // never negative: no bound holds a sign after the check above
    }
  } catch (const std::exception &) {
    throw Usage(std::string(what) + " must be a list like 1,2-3, got: " + std::string(word));
  }

  // Only the empty word means "let the library choose". A word that yields no item asked for something it did not name.
  if (items.empty()) {
    throw Usage(std::string(what)
                + " names nothing (a range goes from its low end to its high end), got: " + std::string(word));
  }
  return items;
}

/** Parses `name=ip[:port]` words, at least `min_peers` of them. Throws `Usage` on a word without `name=`, or on too few
 * words. */
inline commpass::Commpass::RemoteNodesList parse_peers(std::span<char *const> words, std::size_t min_peers) {
  commpass::Commpass::RemoteNodesList peers;
  for (const char *word : words) {
    const std::string argument = word;
    const auto equals = argument.find('=');
    if (equals == std::string::npos || equals == 0) {
      throw Usage("peer must be name=ip[:port], got: " + argument);
    }
    peers.emplace_back(argument.substr(0, equals), argument.substr(equals + 1));
  }
  if (peers.size() < min_peers) {
    throw Usage("need at least " + std::to_string(min_peers) + " name=ip peers, got " + std::to_string(peers.size()));
  }
  return peers;
}

/**
 * Parses a count word of a demo's command line (`<iterations>`, `<requests>`, `<run_s>`): decimal digits only, at least
 * `min`. `std::stoul` is not used: it accepts "-5" as a wrapped number, and on a word too large it throws
 * `std::out_of_range`, not `Usage`. Throws `Usage` naming `what` on a sign, a non-digit, a value above 2^64-1 or
 * below `min`.
 */
inline std::uint64_t parse_count(std::string_view word, std::string_view what, std::uint64_t min = 0) {
  if (word.empty()
      || !std::ranges::all_of(word, [](unsigned char character) { return std::isdigit(character) != 0; })) {
    throw Usage(std::string(what) + " must be a non-negative integer, got: " + std::string(word));
  }
  std::uint64_t value = 0;
  const auto [end, ec] = std::from_chars(word.data(), word.data() + word.size(), value);
  if (ec != std::errc{} || end != word.data() + word.size()) {
    throw Usage(std::string(what) + " is too large: " + std::string(word));
  }
  if (value < min) {
    throw Usage(std::string(what) + " must be at least " + std::to_string(min) + ", got: " + std::string(word));
  }
  return value;
}

/**
 * Parses the whole of a word as one number of type `Number`: a fraction (`double`) or a signed integer. `std::stod`
 * and `std::stoll` are not used: they accept a word that only starts with a number, and on a word with none they
 * throw `std::invalid_argument`, not `Usage`. The caller checks the sign and the range. Throws `Usage` naming `what`
 * on a word that is not one finite number of that type.
 */
template<typename Number>
Number parse_number(std::string_view word, std::string_view what) {
  Number value{};
  const auto [end, error] = std::from_chars(word.data(), word.data() + word.size(), value);
  if (error != std::errc{} || end != word.data() + word.size() || !std::isfinite(static_cast<double>(value))) {
    throw Usage(std::string(what) + " must be a number, got: " + std::string(word));
  }
  return value;
}

/** The position of `name`, the local node's, in the peer list: the program's role. Throws `Usage` when it is not in
 * the list. */
inline std::size_t index_of(const commpass::Commpass::RemoteNodesList &peers, const std::string &name) {
  for (std::size_t i = 0; i < peers.size(); ++i) {
    if (peers[i].first == name) {
      return i;
    }
  }
  throw Usage(name + ": not in the peer list");
}

/**
 * Reads the UDP multicast group from COMMPASS_UDP_MULTICAST_GROUP.
 * \return the group, or nothing when the variable is unset or empty.
 * \throws `ConfigError` (`invalid-address`) when the text is not an IPv4 address.
 */
inline std::optional<commpass::net::IpAddress> udp_multicast_group_from_env() {
  const char *env = std::getenv("COMMPASS_UDP_MULTICAST_GROUP");
  if (env == nullptr || *env == '\0') {
    return std::nullopt;
  }
  return commpass::net::IpAddress(std::string(env));
}

/** The words after `argv[first]`, empty when there are none. */
inline std::span<char *const> words_from(int argc, char **argv, int first) {
  if (argc <= first) {
    return {};
  }
  return std::span<char *const>(argv + first, static_cast<std::size_t>(argc - first));
}

}  // namespace examples::args
