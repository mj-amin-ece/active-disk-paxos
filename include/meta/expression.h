#pragma once

#include "meta/payload_tag.h"
#include "meta/state.h"
#include "utils/error.h"
#include "utils/types.h"

#include <fmt/compile.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <vector>

/*
 * The expression of the DSL (layer 5, meta): a format string whose member-pointer arguments become fixed-offset reads
 * of the packet or the state. The text is the eBPF C a kernel-side routine is generated from. `Condition` and `Update`
 * are its two faces. The XDP sub-programs (`xdp/programs/subprogs/`) validate one against the routine's payload and
 * state and paste its text into their program.
 */

namespace commpass::meta {

/**
 * The name of the pointer an expression's member reads through in the generated C: `state` for a member of a
 * `State`, `packet` for a member of the payload type.
 */
template<typename T>
struct PointerName {
  inline static std::string_view value = std::is_base_of_v<State, T> ? "state" : "packet";
};

namespace detail {

/**
 * The compile-time transform of an expression argument before fmt::format sees it in Expression's constructor.
 * A scalar or a string passes through unchanged. A pointer to member (`&Payload::a`) becomes the C text of its
 * read, `"(*(__u32 *) ((packet) + 4))"`. The text comes from the member's offset and size and from the base name
 * (`packet` or `state`) that `PointerName<Class>` gives its class. The fmt library rejects any type that satisfies
 * `std::is_member_pointer` before a formatter specialisation is reached. So the transform happens here, before fmt
 * sees the argument.
 */
template<typename T>
struct expression_argument_transform {
  using output_type = T;

  template<typename U>
  static U &&transform(U &&value) noexcept {
    return std::forward<U>(value);
  }
};

template<typename Class, typename Member>
struct expression_argument_transform<Member Class::*> {
  using output_type = std::string;

  static std::string transform(Member Class::*field) {
    static_assert(sizeof(Member) == 1 || sizeof(Member) == 2 || sizeof(Member) == 4 || sizeof(Member) == 8,
                  "Only 1, 2, 4, 8 bytes are supported");
    static_assert(!std::is_floating_point_v<Member>,
                  "eBPF has no floating point: a DSL member is an integer, a bool or an enum");
    // The read in the generated C: the member's bytes at its offset from the base pointer, as the kernel's
    // fixed-width integer of that size and signedness. An unsigned 4-byte member at offset 4 of the payload
    // reads `(*(__u32 *) ((packet) + 4))`. `__uN` and `__sN` are the names of `<linux/types.h>`, N the width in bits.
    const bool is_unsigned = std::is_unsigned_v<Member>;
    const std::size_t offset = commpass::utils::offset_of(field);
    const std::size_t bytes = sizeof(Member);
    return fmt::format(FMT_COMPILE("(*({}{} *) (({}) + {}))"), is_unsigned ? "__u" : "__s",
                       bytes * utils::BITS_PER_BYTE, PointerName<Class>::value, offset);
  }
};

/**
 * The type fmt::format receives for an argument given as `T`. A member pointer becomes a string. A scalar or a
 * string stays `T`, with the reference it came with. The format string is checked against these types, so they
 * must be the ones the call forwards. A named constant arrives as a reference, and fmt keeps that in the type.
 */
template<typename T>
using expression_argument_transform_t =
    std::conditional_t<std::is_member_pointer_v<std::remove_cvref_t<T>>,
                       typename expression_argument_transform<std::remove_cvref_t<T>>::output_type, T>;

/**
 * The State type a member pointer names (`void` for a packet member or a scalar), and the first such type among
 * an expression's arguments. Also whether every State-naming argument names that one type: the facade offloads the
 * state a kernel-side routine reads, so a routine reads one state.
 */
template<typename T>
struct state_class {
  using type = void;
};

template<typename Class, typename Member>
struct state_class<Member Class::*> {
  using type = std::conditional_t<std::is_base_of_v<State, Class>, Class, void>;
};

template<typename T>
using state_class_t = state_class<std::remove_cvref_t<T>>::type;

template<typename... Ts>
struct first_state {
  using type = void;
};

template<typename T, typename... Rest>
struct first_state<T, Rest...> {
  using type =
      std::conditional_t<!std::is_void_v<state_class_t<T>>, state_class_t<T>, typename first_state<Rest...>::type>;
};

template<typename... Ts>
using first_state_t = first_state<Ts...>::type;

template<typename S, typename... Ts>
inline constexpr bool one_state_v =
    ((std::is_void_v<state_class_t<Ts>> || std::is_same_v<state_class_t<Ts>, S>) && ...);

template<typename... Args>
std::optional<std::type_index> state_type_of() {
  using S = first_state_t<Args...>;
  if constexpr (std::is_void_v<S>) {
    return std::nullopt;
  } else {
    return std::type_index(typeid(S));
  }
}

}  // namespace detail

/** Whether a type may be an expression argument: a scalar, a string, or a member pointer to a scalar. */
template<typename T>
struct is_expression_allowed {
  static constexpr bool value =
      std::is_scalar_v<std::remove_cvref_t<T>> || std::is_same_v<std::remove_cvref_t<T>, std::string>;
};

template<typename Class, typename Member>
struct is_expression_allowed<Member Class::*> {
  static constexpr bool value = is_expression_allowed<std::remove_cvref_t<Member>>::value;
};

template<typename T>
static constexpr bool is_expression_allowed_v = is_expression_allowed<T>::value;

/**
 * An expression of the DSL: a format string over scalars, strings and member pointers, rendered at construction
 * into the C text a kernel-side routine's program pastes in. The member pointers it names are recorded as its
 * fields, so a routine checks them against its payload and its state before the program is generated
 * (`validate`). The one State type they name is recorded too (`state_type`).
 */
class Expression {
 public:
  /** One member an expression reads: which type it belongs to, where it sits, how wide it is. */
  struct Field {
    std::uint16_t type_tag;      ///< `tag_of<Class>()` of the member's class
    std::string_view type_name;  ///< the class's name, for the message
    std::size_t offset;          ///< the member's byte offset in its class
    std::size_t bytes;           ///< the member's width
    bool state;                  ///< whether the class is a `State` (read through `state`) or the payload (`packet`)
  };

 protected:
  std::string m_text;

  /** The State type the member pointers name; nullopt for an expression over the packet and constants only. */
  std::optional<std::type_index> m_state_type;

  /** The members the expression reads, in argument order. */
  std::vector<Field> m_fields;

 private:
  /** Record the member a member-pointer argument names; a scalar or string argument records nothing. */
  template<typename T>
  void record(const T & /*scalar_or_string*/) noexcept {}

  template<typename Class, typename Member>
  void record(Member Class::*field) {
    m_fields.push_back(Field{.type_tag = tag_of<Class>(),
                             .type_name = type_name<Class>(),
                             .offset = commpass::utils::offset_of(field),
                             .bytes = sizeof(Member),
                             .state = std::is_base_of_v<State, Class>});
  }

 public:
  template<typename... Args>
  using FormatString = fmt::format_string<detail::expression_argument_transform_t<Args>...>;

  /**
   * Renders the format string over its arguments into the expression's C text. A scalar or a string is inserted as
   * it is, a member pointer as the read of its member. The member pointers may name one State type at most, a
   * compile-time check: the facade offloads that state when a kernel-side routine built from the expression is
   * registered.
   *
   * \param format_string the format string with its placeholders.
   * \param args the arguments inserted into the placeholders.
   * \tparam Args the types of the arguments.
   * \par Example
   * \code{.cpp}
   * auto e = Expression("{} == {} + 1", &Payload::field, &State::field);
   * e.to_string(); // the text "(*(__u32 *) ((packet) + 4)) == (*(__u32 *) ((state) + 0)) + 1"
   * \endcode
   */
  template<typename... Args>
    requires(is_expression_allowed_v<Args> && ...)
  explicit Expression(FormatString<Args...> format_string, Args &&...args)
      : m_text(fmt::format(
            format_string,
            detail::expression_argument_transform<std::remove_cvref_t<Args>>::transform(std::forward<Args>(args))...)),
        m_state_type(detail::state_type_of<Args...>()) {
    static_assert(detail::one_state_v<detail::first_state_t<Args...>, Args...>,
                  "an expression reads one state: its member pointers must name a single State type");
    (record(args), ...);
  }

  /** The C text of the expression, as the generated program pastes it. */
  [[nodiscard]] std::string to_string() const { return m_text; }

  /** The State type this expression's member pointers name; nullopt when it reads no state. */
  [[nodiscard]] std::optional<std::type_index> state_type() const noexcept { return m_state_type; }

  /** The members the expression reads, in argument order. */
  [[nodiscard]] std::span<const Field> fields() const noexcept { return m_fields; }

  /**
   * Checks the fields against the routine that will run the expression. Every packet field belongs to the payload
   * type `payload_tag` and lies within `packet_size` bytes; every state field lies within `state_size` bytes.
   * \throws `ConfigError` (`dsl-field`) when a field names another type than the payload or the state, or lies past
   * their size. The message names the member, its offset and the size it exceeds.
   */
  void validate(std::uint16_t payload_tag, std::size_t packet_size, std::size_t state_size) const {
    for (const Field &field : m_fields) {
      const std::string where = fmt::format("the expression names a member of {} at offset {} ({} bytes)",
                                            field.type_name, field.offset, field.bytes);
      if (field.state) {
        if (field.offset + field.bytes > state_size) {
          throw ConfigError(ErrorCode::DSL_FIELD,
                            fmt::format("{}: past the state's size ({} bytes)", where, state_size));
        }
        continue;
      }

      // A packet field: of the routine's payload type, and within the payload.
      if (field.type_tag != payload_tag) {
        throw ConfigError(ErrorCode::DSL_FIELD,
                          fmt::format("{}: not the payload (tag {}) nor the state", where, payload_tag));
      }
      if (field.offset + field.bytes > packet_size) {
        throw ConfigError(ErrorCode::DSL_FIELD,
                          fmt::format("{}: past the payload's size ({} bytes)", where, packet_size));
      }
    }
  }
};

}  // namespace commpass::meta
