#include "utils/logger.h"

#include <array>
#include <fmt/color.h>

/*
 * The logger's coloured level tokens (layer 1, utils): formatted once per level here, the one unit that instantiates
 * fmt's styled formatting (\see detail::level_prefix in the header for why).
 */

namespace commpass::detail {

const std::string &level_prefix(LogLevel level) {
  static const std::array<std::string, 5> PREFIXES = {
      fmt::format(fmt::emphasis::bold | fmt::fg(fmt::color::gray), "DEBUG"),
      fmt::format(fmt::fg(fmt::color::cornflower_blue), "INFO"),
      fmt::format(fmt::fg(fmt::color::yellow), "WARNING"),
      fmt::format(fmt::fg(fmt::color::red), "ERROR"),
      fmt::format(fmt::emphasis::bold | fmt::fg(fmt::color::red), "CRITICAL"),
  };
  return PREFIXES[static_cast<std::size_t>(level)];
}

}  // namespace commpass::detail
