#pragma once

// Reflection-based enum utilities for freestanding C++26 (`-freflection`).
//
// Provides generic compile-time and runtime conversions for any enum type
// without hand-written `switch` tables:
//   - `enum_name(value)` / `enum_name(value, fallback)`
//   - `enum_from_name<E>(name)`
//   - `enum_cast<E>(raw_integer)`
//
// By default each enumerator's string representation is its C++ identifier
// (`std::meta::identifier_of`). Individual enumerators may override their
// display label with a C++26 annotation:
//
//   enum class Level : uint8_t {
//       Debug [[= enum_label{"[DEBUG] "}]],
//       Info  [[= enum_label{"[INFO] "}]],
//   };

#include <concepts>
#include <cstddef>
#include <meta>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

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

}  // namespace enum_detail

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
