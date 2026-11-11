#pragma once

#include <type_traits>

/*
 * The state base (layer 5, meta): the marker every application state derives from, and the trait that says a type is a
 * state. A state has standard layout, so the same bytes are read by user space and by the kernel-side routines. The
 * facade creates states (`create_state`); the DSL names their members.
 */

namespace commpass {

/**
 * The base of every application state: a marker with no members, by which a type is recognised as a state. A state
 * derives from it and has standard layout.
 *
 * The layout rule is what lets a kernel-side routine share a state. An offloaded state lives in a BPF map that user
 * space maps over the state's address, so the program and the application read the same bytes. The members of a
 * standard-layout class sit at fixed offsets, which the generated C reads them at.
 */
class State {
 public:
  State() = default;
};

static_assert(std::is_standard_layout_v<State>);

/** Whether `SubState` is a state: it derives from `State` and has standard layout. */
template<typename SubState>
static constexpr bool is_state_v = std::is_base_of_v<State, SubState> && std::is_standard_layout_v<SubState>;

}  // namespace commpass
