#pragma once

// Reflection-based enum utilities for freestanding C++26 (`-freflection`).
//
// Provides generic compile-time and runtime conversions for any enum type
// without hand-written `switch` tables:
//   - `enum_name(value)` / `enum_name(value, fallback)`
//   - `enum_from_name<E>(name)`
//   - `enum_cast<E>(raw_integer)`
//   - Opt-in `formatter<E>` integration via `[[= enum_format{}]]` (or
//     `[[= enum_format{"fallback"}]]`) and reusable `enum_formatter<E, Config>`.
//   - Opt-in bitmask operators (`|`, `&`, `^`, `~`, `|=`, `&=`, `^=`, and
//     `has_flag`) via `[[= enum_bitmask{}]]` and the `BitmaskEnum` concept.
//
// By default each enumerator's string representation is its C++ identifier
// (`std::meta::identifier_of`). Individual enumerators may override their
// display label with a C++26 annotation:
//
//   enum class [[= enum_format{"[UNKNOWN] "}]] Level : uint8_t {
//       Debug [[= enum_label{"[DEBUG] "}]],
//       Info  [[= enum_label{"[INFO] "}]],
//   };
//
// For external enums or custom overrides, specialize `formatter<E>` manually by
// inheriting from `enum_formatter<E, enum_format{"..."}>`.

#include <concepts>
#include <cstddef>
#include <meta>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "util/format.h"

// Structural annotation payload overriding an enumerator's reflected name.
// Stored as a fixed-capacity character array (no pointers) so `[[= enum_label{"..."}]]`
// satisfies C++26 constant-reflection requirements directly.
struct enum_label {
    static constexpr size_t MAX_LEN = 64;

    char data[MAX_LEN]{};
    size_t len = 0;

    template <size_t N>
    consteval enum_label(const char (&str)[N]) noexcept : len(N - 1) {
        static_assert(N > 0, "enum_label string must be NUL-terminated");
        static_assert(N - 1 <= MAX_LEN, "enum_label exceeds MAX_LEN");
        for(size_t i = 0; i < N - 1; ++i) {
            this->data[i] = str[i];
        }
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view{this->data, this->len};
    }
};

// Structural annotation opting an enum type into `formatter<E>` support with
// an optional fallback string for unrecognized runtime values (default:
// `"unknown"`).
struct enum_format {
    static constexpr size_t MAX_LEN = enum_label::MAX_LEN;

    char fallback[MAX_LEN]{};
    size_t len = 0;

    consteval enum_format() noexcept : enum_format("unknown") {}

    template <size_t N>
    consteval enum_format(const char (&str)[N]) noexcept : len(N - 1) {
        static_assert(N > 0, "enum_format fallback string must be NUL-terminated");
        static_assert(N - 1 <= MAX_LEN, "enum_format fallback exceeds MAX_LEN");
        for(size_t i = 0; i < N - 1; ++i) {
            this->fallback[i] = str[i];
        }
    }

    [[nodiscard]] constexpr std::string_view fallback_view() const noexcept {
        return std::string_view{this->fallback, this->len};
    }
};

// Structural annotation opting an unsigned enum type into bitwise operators
// (`|`, `&`, `^`, `~`, `|=`, `&=`, `^=`) and `has_flag()`.
struct enum_bitmask {};

namespace enum_detail {

template <std::meta::info Enumerator>
consteval std::string_view enumerator_name() noexcept {
    constexpr auto anns =
        std::define_static_array(std::meta::annotations_of_with_type(Enumerator, ^^enum_label));
    static_assert(anns.size() <= 1, "enum_label: at most one annotation allowed per enumerator");
    if constexpr(anns.size() == 1) {
        constexpr enum_label label = std::meta::extract<enum_label>(anns[0]);
        return std::string_view{std::define_static_string(label.view()), label.len};
    } else {
        return std::meta::identifier_of(Enumerator);
    }
}

template <typename E>
    requires std::is_enum_v<E>
inline constexpr auto ENUMERATORS = std::define_static_array(std::meta::enumerators_of(^^E));

template <typename E>
    requires std::is_enum_v<E>
consteval bool has_enum_format_fn() noexcept {
    constexpr auto anns =
        std::define_static_array(std::meta::annotations_of_with_type(^^E, ^^enum_format));
    static_assert(anns.size() <= 1, "enum_format: at most one annotation allowed per enum");
    return anns.size() == 1;
}

template <typename E>
    requires std::is_enum_v<E>
inline constexpr bool HAS_ENUM_FORMAT = has_enum_format_fn<E>();

template <typename E>
    requires std::is_enum_v<E> && HAS_ENUM_FORMAT<E>
consteval enum_format enum_format_config() noexcept {
    constexpr auto anns =
        std::define_static_array(std::meta::annotations_of_with_type(^^E, ^^enum_format));
    return std::meta::extract<enum_format>(anns[0]);
}

template <typename E>
    requires std::is_enum_v<E>
consteval bool has_enum_bitmask_fn() noexcept {
    constexpr auto anns =
        std::define_static_array(std::meta::annotations_of_with_type(^^E, ^^enum_bitmask));
    static_assert(anns.size() <= 1, "enum_bitmask: at most one annotation allowed per enum");
    if constexpr(anns.size() == 1) {
        static_assert(std::is_unsigned_v<std::underlying_type_t<E>>,
                      "enum_bitmask requires an unsigned underlying type");
        return true;
    } else {
        return false;
    }
}

template <typename E>
    requires std::is_enum_v<E>
inline constexpr bool HAS_ENUM_BITMASK = has_enum_bitmask_fn<E>();

}  // namespace enum_detail

// Concept matching enum types annotated with `[[= enum_bitmask{}]]`.
template <typename E>
concept BitmaskEnum = std::is_enum_v<E> && enum_detail::HAS_ENUM_BITMASK<E>;

template <BitmaskEnum E>
[[nodiscard]] constexpr E operator| (E lhs, E rhs) noexcept {
    using U = std::underlying_type_t<E>;
    return static_cast<E>(static_cast<U>(lhs) | static_cast<U>(rhs));
}

template <BitmaskEnum E>
[[nodiscard]] constexpr E operator& (E lhs, E rhs) noexcept {
    using U = std::underlying_type_t<E>;
    return static_cast<E>(static_cast<U>(lhs) & static_cast<U>(rhs));
}

template <BitmaskEnum E>
[[nodiscard]] constexpr E operator^ (E lhs, E rhs) noexcept {
    using U = std::underlying_type_t<E>;
    return static_cast<E>(static_cast<U>(lhs) ^ static_cast<U>(rhs));
}

template <BitmaskEnum E>
[[nodiscard]] constexpr E operator~(E value) noexcept {
    using U = std::underlying_type_t<E>;
    return static_cast<E>(~static_cast<U>(value));
}

template <BitmaskEnum E>
constexpr E& operator|= (E& lhs, E rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

template <BitmaskEnum E>
constexpr E& operator&= (E& lhs, E rhs) noexcept {
    lhs = lhs & rhs;
    return lhs;
}

template <BitmaskEnum E>
constexpr E& operator^= (E& lhs, E rhs) noexcept {
    lhs = lhs ^ rhs;
    return lhs;
}

template <BitmaskEnum E>
[[nodiscard]] constexpr bool has_flag(E value, E flag) noexcept {
    return (value & flag) == flag;
}

// Return the reflected label (or C++ identifier if unannotated) for `value`,
// or `std::nullopt` when `value` does not match any declared enumerator.
template <typename E>
    requires std::is_enum_v<E>
[[nodiscard]] constexpr std::optional<std::string_view>
    enum_name([[maybe_unused]] E value) noexcept {
    template for(constexpr std::meta::info e: enum_detail::ENUMERATORS<E>) {
        if(value == [:e:]) {
            return enum_detail::enumerator_name<e>();
        }
    }
    return std::nullopt;
}

// Return the reflected label for `value`, or `fallback` if unrecognised.
template <typename E>
    requires std::is_enum_v<E>
[[nodiscard]] constexpr std::string_view enum_name(E value, std::string_view fallback) noexcept {
    return enum_name(value).value_or(fallback);
}

// Parse `name` against each declared enumerator's reflected label (or C++
// identifier when unannotated). Returns `std::nullopt` when no enumerator
// matches.
template <typename E>
    requires std::is_enum_v<E>
[[nodiscard]] constexpr std::optional<E>
    enum_from_name([[maybe_unused]] std::string_view name) noexcept {
    template for(constexpr std::meta::info e: enum_detail::ENUMERATORS<E>) {
        if(name == enum_detail::enumerator_name<e>()) {
            return [:e:];
        }
    }
    return std::nullopt;
}

// Convert a raw integer into `E` if and only if it fits in `E`'s underlying
// type and matches a declared enumerator.
template <typename E, typename T>
    requires std::is_enum_v<E> && std::integral<T> && (!std::same_as<T, bool>)
[[nodiscard]] constexpr std::optional<E> enum_cast(T raw) noexcept {
    using underlying = std::underlying_type_t<E>;
    if(!std::in_range<underlying>(raw)) {
        return std::nullopt;
    }
    [[maybe_unused]] const E candidate = static_cast<E>(static_cast<underlying>(raw));
    template for(constexpr std::meta::info e: enum_detail::ENUMERATORS<E>) {
        if(candidate == [:e:]) {
            return candidate;
        }
    }
    return std::nullopt;
}

// Reusable formatter base for non-empty enums.
// - Default `{}`, `{:s}`, and alignment/fill/width specs format `enum_name(v, fallback)`.
// - Explicit integer type specs (`d`/`x`/`X`/`b`/`B`/`o` with optional sign/`#`/`0`/width/align)
//   format `std::to_underlying(v)` via `formatter<std::underlying_type_t<E>>`.
template <typename E, enum_format Config = enum_format{}>
    requires std::is_enum_v<E>
struct enum_formatter {
    static_assert(!enum_detail::ENUMERATORS<E>.empty(),
                  "enum_formatter requires an enum with at least one enumerator");

    constexpr bool parse(std::string_view spec) noexcept {
        if(spec.empty()) {
            m_use_underlying = false;
            return m_str_fmt.parse(spec);
        }
        const std::optional<format_detail::format_spec> parsed =
            format_detail::parse_spec_body(spec);
        if(!parsed.has_value()) {
            return false;
        }
        if(format_detail::is_integer_type(parsed->type)) {
            m_use_underlying = true;
            return m_int_fmt.parse(spec);
        }
        m_use_underlying = false;
        return m_str_fmt.parse(spec);
    }

    constexpr void format(E value, FormatSink& out) const noexcept {
        if(m_use_underlying) {
            m_int_fmt.format(std::to_underlying(value), out);
        } else {
            m_str_fmt.format(enum_name(value, Config.fallback_view()), out);
        }
    }

private:
    bool m_use_underlying = false;
    formatter<std::string_view> m_str_fmt{};
    formatter<std::underlying_type_t<E>> m_int_fmt{};
};

// Opt-in formatter partial specialization for enums annotated with
// `[[= enum_format{}]]` or `[[= enum_format{"..."}]]`. Explicit full
// specializations of `formatter<E>` still take precedence.
template <typename E>
    requires std::is_enum_v<E> && enum_detail::HAS_ENUM_FORMAT<E>
struct formatter<E> : enum_formatter<E, enum_detail::enum_format_config<E>()> {};
