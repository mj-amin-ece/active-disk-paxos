#include "commpass.h"

#include <gtest/gtest.h>
#include <type_traits>

// The facade is movable, so `std::optional<Commpass>` and containers can hold one; the pimpl makes the move a
// pointer swap.
static_assert(std::is_nothrow_move_constructible_v<commpass::Commpass>);
static_assert(std::is_nothrow_move_assignable_v<commpass::Commpass>);
static_assert(!std::is_copy_constructible_v<commpass::Commpass>);

namespace {
// True when `T` is defined where the concept is first checked, false when it is only declared.
template<typename T>
concept Defined = requires { sizeof(T); };
}  // namespace

// analysis/layering/check_includes.py (rule 3) reads the header's include lines. This test checks what a program
// sees of the same rule. This file includes the facade alone, so the dispatcher, which the facade only declares,
// must stay undefined here. An include of `xdp/programs/dispatcher.h` anywhere under `commpass.h` defines it.
TEST(FacadeTraits, TheHeaderIncludesOnlyWhatItsSignaturesNeed) {
  EXPECT_FALSE(Defined<commpass::xdp::Dispatcher>) << "commpass.h pulls in the dispatcher's header";
}
