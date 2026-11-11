#pragma once
// A command line for the tests of the examples' parsers. A parser takes the words as `main` gets them, pointers to
// characters it may write. A test's words are string literals, so this owns a writable copy of each.

#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace test_support {

/** The words of a command line, held as `argv` holds them. */
class CommandLine {
 public:
  CommandLine(std::initializer_list<std::string_view> words) {
    m_storage.reserve(words.size());
    for (const std::string_view word : words) {
      m_storage.emplace_back(word);
    }

    m_pointers.reserve(m_storage.size());
    for (std::string &word : m_storage) {
      m_pointers.push_back(word.data());
    }
  }

  // A copy's pointers would name the original's characters. A move keeps the strings where they are.
  CommandLine(const CommandLine &) = delete;
  CommandLine &operator=(const CommandLine &) = delete;
  CommandLine(CommandLine &&) = default;
  CommandLine &operator=(CommandLine &&) = default;
  ~CommandLine() = default;

  /** The words, as the span a parser takes. */
  [[nodiscard]] std::span<char *const> words() const noexcept { return m_pointers; }

 private:
  std::vector<std::string> m_storage;
  std::vector<char *> m_pointers;
};

}  // namespace test_support
