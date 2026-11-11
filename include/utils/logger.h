#pragma once

#include <atomic>
#include <cstdint>
#include <fmt/format.h>
#include <string>
#include <string_view>

/*
 * The logger of the library (layer 1, utils): one per process, with five levels and a coloured level token in front of
 * every line. It also has a hex dump for the data path's debugging. Every layer above logs through `Logger::get()`; the
 * examples print their records to stdout themselves, never through it.
 */

namespace commpass {

/**
 * Enum class representing the log level.
 * The levels are in increasing order of severity.
 */
enum class LogLevel { DEBUG, INFO, WARNING, ERROR, CRITICAL };

namespace detail {

/**
 * The level's name in its colour and style, formatted once per level in `src/utils/logger.cpp`. The styled
 * `fmt::format(text_style, ...)` of `<fmt/color.h>` is a template that instantiates fmt's whole formatter in every
 * unit that calls it, floats included. GCC 13 at -O3 trips a false `-Warray-bounds` in fmt 9's float code in some
 * of those units. So the tokens are formatted in one unit, and the others read the strings.
 */
[[nodiscard]] const std::string &level_prefix(LogLevel level);

}  // namespace detail

/**
 * The process-wide logger: one instance per process (`Logger::get()`), shared by every `Commpass` instance and
 * meant for the library's own lines; a program may use it too.
 *
 * Five levels, DEBUG to CRITICAL; a line prints when its level is at or above the level in force. The level
 * starts at `DEFAULT_LEVEL` (WARNING, in every build); `Commpass::init` applies `Options::log_level` over it and
 * `set_level` changes it at any time. The level is atomic, since two inits may overlap and a program may log from
 * its own threads. The output is not synchronised, so lines written at once from several threads may interleave.
 *
 * A line starts with its level's name in brackets, in the level's colour and style; the message follows uncoloured.
 *
 * \par Example
 * \code{.cpp}
 * Logger::get().set_level(LogLevel::INFO);
 * Logger::get().info("This is an info message");    // prints "[INFO] This is an info message", INFO in blue
 * Logger::get().debug("This line is not printed");  // prints nothing, since DEBUG is below INFO
 * Logger::get().set_level(LogLevel::DEBUG);
 * Logger::get().debug("This is a debug message");   // prints "[DEBUG] This is a debug message", DEBUG in bold grey
 * \endcode
 */
class Logger {
 public:
  /**
   * The level the process starts at, the same in every build: WARNING. A warning is the library telling the user
   * it decided something on their behalf (a backend fallback, a clamped buffer). A program's output must not
   * change with its build type. `Options::log_level` sets the level a program wants.
   */
  static constexpr auto DEFAULT_LEVEL = LogLevel::WARNING;

 private:
  // The level in force. An atomic: two instances' inits may overlap, each applying its Options::log_level, and a
  // program may log from its own threads; the last writer wins. Relaxed loads on the hot path: a level change need
  // not be seen by an in-flight line.
  std::atomic<LogLevel> m_level{DEFAULT_LEVEL};

  /** The classic hexdump row: sixteen bytes, an extra space after the eighth to read the row in two halves. */
  static constexpr std::uint32_t HEXDUMP_BYTES_PER_ROW = 16;
  static constexpr std::uint32_t HEXDUMP_HALF_ROW = HEXDUMP_BYTES_PER_ROW / 2;

  /** Private: `get()` builds the one instance. */
  Logger() = default;

 public:
  Logger(const Logger &) = delete;
  void operator=(const Logger &) = delete;
  Logger(Logger &&) = delete;
  void operator=(Logger &&) = delete;

  /** The process's one logger, built on the first call. */
  static Logger &get() {
    static Logger instance;
    return instance;
  }

  /** Sets the level in force: a line below `level` is not printed from here on. */
  void set_level(LogLevel level) noexcept { m_level.store(level, std::memory_order_release); }

  /**
   * The level in force right now. `DEFAULT_LEVEL` is only the level the process starts at: `Commpass::init` applies
   * `Options::log_level` over it, and any code may call `set_level`. Code that lowers the level for a scope and then
   * puts it back must therefore restore what it read here, not the default.
   */
  [[nodiscard]] LogLevel level() const noexcept { return m_level.load(std::memory_order_relaxed); }

  /**
   * Prints one line at `level` when `level` is at or above the level in force: the level's name in brackets, then
   * the message. The message is formatted as `fmt::print` formats it.
   * \tparam level the line's level
   * \param format the message's format string, in fmt's syntax
   * \param args the values the format string names
   */
  template<LogLevel level, typename... Args>
  void log(fmt::format_string<Args...> format, Args &&...args) const {
    if (level >= m_level.load(std::memory_order_relaxed)) {
      fmt::print("[{}] {}\n", detail::level_prefix(level), fmt::format(format, std::forward<Args>(args)...));
    }
  }

  /** Prints one line at DEBUG. \see log */
  template<typename... Args>
  void debug(fmt::format_string<Args...> format, Args &&...args) const {
    log<LogLevel::DEBUG>(format, std::forward<Args>(args)...);
  }

  /** Prints one line at INFO. \see log */
  template<typename... Args>
  void info(fmt::format_string<Args...> format, Args &&...args) const {
    log<LogLevel::INFO>(format, std::forward<Args>(args)...);
  }

  /** Prints one line at WARNING. \see log */
  template<typename... Args>
  void warning(fmt::format_string<Args...> format, Args &&...args) const {
    log<LogLevel::WARNING>(format, std::forward<Args>(args)...);
  }

  /** Prints one line at ERROR. \see log */
  template<typename... Args>
  void error(fmt::format_string<Args...> format, Args &&...args) const {
    log<LogLevel::ERROR>(format, std::forward<Args>(args)...);
  }

  /** Prints one line at CRITICAL. \see log */
  template<typename... Args>
  void critical(fmt::format_string<Args...> format, Args &&...args) const {
    log<LogLevel::CRITICAL>(format, std::forward<Args>(args)...);
  }

  /**
   * Prints the hexdump of `length` bytes at `bytes` when `level` is at or above the level in force. Each row has
   * three columns: the offset in hexadecimal, sixteen bytes in hexadecimal, and the same bytes as ASCII.
   * \tparam level the dump's level
   * \param bytes the first byte to dump
   * \param length how many bytes to dump
   */
  template<LogLevel level>
  [[maybe_unused]] void hexdump(const std::uint8_t *bytes, std::uint32_t length) {
    if (level < m_level.load(std::memory_order_relaxed)) {
      return;
    }
    fmt::print("[{}] Hexdump:\n", detail::level_prefix(level));
    for (std::uint32_t row = 0; row < length; row += HEXDUMP_BYTES_PER_ROW) {
      // The offset, then the row's bytes in hexadecimal; a short last row is padded.
      fmt::print("{:08x}  ", row);
      for (std::uint32_t column = 0; column < HEXDUMP_BYTES_PER_ROW; column++) {
        if (row + column < length) {
          fmt::print("{:02x} ", bytes[row + column]);
        } else {
          fmt::print("   ");
        }
        if (column + 1 == HEXDUMP_HALF_ROW) {
          fmt::print(" ");
        }
      }
      fmt::print(" ");

      // The same bytes as ASCII, a dot for each that does not print.
      for (std::uint32_t column = 0; column < HEXDUMP_BYTES_PER_ROW; column++) {
        if (row + column < length) {
          const std::uint8_t byte = bytes[row + column];
          const bool printable = byte >= ' ' && byte <= '~';  // the printable ASCII range, space to tilde
          fmt::print("{}", printable ? static_cast<char>(byte) : '.');
        } else {
          fmt::print(" ");
        }
      }
      fmt::print("\n");
    }
  }
};

}  // namespace commpass
