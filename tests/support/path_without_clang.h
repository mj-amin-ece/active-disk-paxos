#pragma once

// Test-only: PATH without clang for the rest of a scope. With it a test shows that the store serves a hit without a
// compiler, and that a miss on a node without clang throws `ConfigError` (`compiler-missing`). An empty directory
// becomes the whole search path; the destructor puts the previous value back.
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <optional>
#include <string>
#include <unistd.h>

namespace test_support {

class PathWithoutClang {
 public:
  PathWithoutClang()
      : m_directory(std::filesystem::temp_directory_path() / fmt::format("commpass-no-clang-{}", getpid())) {
    if (const char *path = std::getenv("PATH")) {
      m_previous = path;
    }
    std::filesystem::create_directories(m_directory);
    setenv("PATH", m_directory.c_str(), 1);
  }

  ~PathWithoutClang() {
    if (m_previous) {
      setenv("PATH", m_previous->c_str(), 1);
    } else {
      unsetenv("PATH");
    }
    std::filesystem::remove_all(m_directory);
  }

  PathWithoutClang(const PathWithoutClang &) = delete;
  PathWithoutClang &operator=(const PathWithoutClang &) = delete;

 private:
  std::filesystem::path m_directory;
  std::optional<std::string> m_previous;
};

}  // namespace test_support
