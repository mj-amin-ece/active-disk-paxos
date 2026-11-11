#pragma once

// Test-only access to an instance's loop (a friend of Commpass): the grace Options::balanced_grace set.
#include "commpass.h"
#include "runtime/async/types.h"

namespace test_support {

struct LoopAccess {
  /** The loop's BALANCED grace: how long it keeps polling after an event before it blocks. */
  static commpass::async::Duration grace(const commpass::Commpass &instance) noexcept { return instance.grace(); }
};

}  // namespace test_support
