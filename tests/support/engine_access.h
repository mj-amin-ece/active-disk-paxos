#pragma once

#include "net/position.h"
#include "runtime/registers/engine.h"

#include <cstddef>

// Test-only access to the register engine (a friend of registers::Engine). It is the seam of the one-sided
// retirement, since soft-RoCE cannot fail a completion, and gives a probe's answer without a wire. The only test
// hook in the engine.
namespace test_support {

struct EngineAccess {
  /** The rank retired on the one-sided plane, as a failed completion would. */
  static void retire(commpass::registers::Engine &engine, std::size_t rank) { engine.retire(rank); }

  /** A PROBE_ACK from `sender`, as the handler would take it. */
  static void answer_probe(commpass::registers::Engine &engine, commpass::net::Position sender) {
    engine.note_probe_answer(sender);
  }
};

}  // namespace test_support
