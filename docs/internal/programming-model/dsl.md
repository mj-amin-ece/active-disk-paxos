# Condition and update DSL

!!! info "Source of truth"
    [`include/meta/condition.h`](https://github.com/swystems/commpass/blob/main/include/meta/condition.h),
    [`include/meta/update.h`](https://github.com/swystems/commpass/blob/main/include/meta/update.h),
    [`include/meta/expression.h`](https://github.com/swystems/commpass/blob/main/include/meta/expression.h).

[Kernel-side routines](kernel-actions.md) need their condition and updates
expressed as eBPF C and emitted at registration time. commpass offers a
small DSL on top of `fmt::format` for that. Its classes are
`meta::Condition`, `meta::Update`, and `meta::Updates` (a list of updates).

## Three classes

```cpp
namespace commpass::meta {

  class Condition : public Expression {
    template<typename... Args>
    explicit Condition(FormatString<Args...> format_string, Args &&...args);
    static Condition none() noexcept;          // always true
  };

  class Update    : public Expression {
    template<typename... Args>
    explicit Update(FormatString<Args...> format_string, Args &&...args);
  };

  class Updates {                               // owns std::vector<Update>
    template<typename... Args>
      requires(std::same_as<Update, std::remove_cvref_t<Args>> && ...)
    explicit Updates(Args &&...updates);
    Updates(std::initializer_list<Update> updates);
    std::string to_string() const noexcept;     // "u1;\nu2;\n…"
  };

}

namespace commpass {
  using C = meta::Condition;
  using U = meta::Update;
}
```

The aliases `C` and `U` live in the `commpass` namespace for terse
kernel-side registrations.

## How the format string works

`Condition` and `Update` are thin wrappers around `meta::Expression`, which
calls `fmt::format(format_string, args...)` at construction. The work is in
`meta::detail::expression_argument_transform` of
[`include/meta/expression.h`](https://github.com/swystems/commpass/blob/main/include/meta/expression.h).
Each argument goes through a compile-time transform before fmt sees it.
Scalars and strings pass through unchanged. A pointer to member becomes a
string of the form `"(*(__u32 *) ((packet) + 4))"`. The offset comes from
`commpass::utils::offset_of(field)` and the size from `sizeof(Member)`. fmt
then sees a plain string and substitutes it into the placeholder.

The transform runs before fmt because fmt rejects any type that satisfies
`std::is_member_pointer`, so a `fmt::formatter<Member Class::*>`
specialisation would never be reached.

The expression also records every member it names as a
`meta::Expression::Field`: the class's tag, its name, the member's offset
and width, and whether the class is a `State`. The fields are readable
through `fields()`. A kernel-side registration validates them before any
program is generated, with
`Expression::validate(payload_tag, packet_size, state_size)`. A packet
member must belong to the routine's payload type and lie within it, and a
state member must lie within the state. A violation throws `ConfigError`
(`dsl-field`), naming the type, the offset and the width.

For a packet field of `N` bytes at offset `off`, the transform emits:

```c
(*(__sN8 *) ((packet) + off))      // signed
(*(__uN8 *) ((packet) + off))      // unsigned
```

For a field of a `State`-derived class the base pointer becomes `state`:

```c
(*(__sN8 *) ((state) + off))
```

The base name is chosen by `meta::PointerName<T>::value`, which checks
`std::is_base_of_v<State, T>`.

!!! warning "Field width restrictions"
    The transform `static_assert`s that `sizeof(Member)` is 1, 2, 4 or 8 and
    refuses a floating-point member, since eBPF has no floating point. A
    `bool` member is read as a one-byte unsigned integer (`__u8`), an enum as
    the integer of its width. Composite fields (structs, arrays) are not
    members the transform can read. Use `int8_t`, `uint16_t`, `int32_t`,
    `uint64_t`, `bool`, or an enum with a fixed underlying type.

## Conditions

`Condition("expr", args...)` produces one eBPF C expression that the
generated routine evaluates as a boolean.

```cpp
auto cond_eq      = C("{} == 3",      &Message::kind);
auto cond_field   = C("{} == {}",     &Message::kind, &Message::value);
auto cond_state   = C("{} > {}",      &Message::kind, &SharedState::marker);
auto cond_literal = C("{} == 0xCAFE", &Message::value);
auto cond_always  = C::none();             // Condition("1")
```

Sub-expressions combine inline with the C operators eBPF accepts:

```cpp
auto cond = C("{} == 3 && {} != 0", &Message::kind, &Message::value);
```

!!! tip "Use `C::none()` for always true"
    `C::none()` is the documented alias; `C("1 == 1")` says the same thing
    in a roundabout way.

## Updates

`Update` has the same shape but produces a statement; `Updates` packs a
sequence of statements together.

```cpp
auto u1 = U("{} = 2",        &Message::kind);
auto u2 = U("{} = {}",       &Message::value, &SharedState::marker);
auto u3 = U("{} = {} + 1",   &SharedState::marker, &SharedState::marker);

instance.ack_kernel<Message>(C::none(), {u1, u2, u3});
```

`meta::Updates::to_string()` joins the updates with `";\n"`. The program
runs them in registration order.

## Worked example

From [`examples/ack_kernel.cpp`](https://github.com/swystems/commpass/blob/main/examples/ack_kernel.cpp):

```cpp
struct Message { int kind; int value; };
struct SharedState : commpass::State { int marker{}; int untouched{}; };
constexpr int MATCHING_KIND = 3;

instance.ack_kernel<Message>(
    meta::Condition("{} == {}", &Message::kind, MATCHING_KIND),
    { U("{} = 2",   &Message::kind),
      U("{} = 100", &Message::value),
      U("{} = 3",   &SharedState::marker) });
```

`MATCHING_KIND` is a scalar argument, rendered as its value: the sender
sends the same constant. It expands, roughly, to:

```c
if ((*(__s32 *)((packet) + 0)) == 3) {
    (*(__s32 *)((packet) + 0))  = 2;
    (*(__s32 *)((packet) + 4))  = 100;
    (*(__s32 *)((state)  + 0))  = 3;
}
```

The offsets 0, 4 and 0 come from `commpass::utils::offset_of(field)`,
measured on a default-constructed object of the class.

## Allowed argument types

Beyond member pointers, the formatter accepts scalars and `std::string`
only (`is_expression_allowed_v` in `expression.h`; a member pointer is
allowed when its member is):

```cpp
template<typename T>
struct is_expression_allowed {
  static constexpr bool value = std::is_scalar_v<std::remove_cvref_t<T>>
                             || std::is_same_v<std::remove_cvref_t<T>, std::string>;
};
```

A scalar argument may be a literal, a variable, or a named constant such as
`MATCHING_KIND` in the worked example. The expression renders its value into
the text when it is constructed.

Composite literals (structs, arrays) are not formattable: break them down
field by field. A member pointer's class must be default-constructible,
because the offset is measured on an object. The DSL's packet and state
types are aggregates, so this costs nothing.

## Common pitfalls

- **A mismatched `{}` count.** `fmt::format` is strict: a missing argument
  is a compile-time error.
- **A payload without standard layout.** The DSL assumes byte-offset
  access. Use plain structs.
- **Bit-fields.** Not supported; the formatter has no notion of sub-byte
  access.
- **The wrong base.** Member pointers of the payload type resolve against
  `(packet)`, member pointers of a `State` subclass against `(state)`. Mixing
  them in one update is fine; mixing payload types in one routine is not.

Member pointers are runtime values to the transform, since the offset comes
from `utils::offset_of` at call time. Selecting the target field
dynamically works: one registration per peer, each writing its own state
slot picked from an array of member pointers. See
[`examples/fd.cpp`](https://github.com/swystems/commpass/blob/main/examples/fd.cpp)
(`--topology all --plane xdp --hb-send mcast`) and
`tests/unit/meta/expression_test.cpp`.
