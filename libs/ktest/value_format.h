#pragma once

// Freestanding diagnostic value formatting, byte-span diffing, and mixed-width
// integer comparison helpers for KTest v2 assertions.
//
// `format_value()` formats arbitrary C++ values into a `FormatSink` without
// copying `T`, heap allocation, exceptions, or RTTI, using C++26 reflection to
// inspect unannotated enums and plain structs with public fields.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <meta>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "uapi/err_name.h"
#include "util/ascii.h"
#include "util/enum.h"
#include "util/format.h"

namespace ktest {

// Maximum nesting depth for recursive formatting (optional, expected, structs).
inline constexpr size_t MAX_FORMAT_DEPTH = 3;

// Maximum number of fields displayed when reflecting a plain struct/class.
inline constexpr size_t MAX_STRUCT_FIELDS = 8;

// Maximum bytes scanned when previewing a `const char*` / `char*` pointer.
inline constexpr size_t MAX_CSTR_PREVIEW = 64;

namespace format_value_detail {

template <typename T>
inline constexpr bool is_optional_v = false;

template <typename U>
inline constexpr bool is_optional_v<std::optional<U>> = true;

template <typename T>
inline constexpr bool is_expected_v = false;

template <typename U, typename E>
inline constexpr bool is_expected_v<std::expected<U, E>> = true;

template <typename T>
consteval bool is_reflectable_struct_fn() noexcept {
    if constexpr(!std::is_class_v<T> || std::is_polymorphic_v<T>) {
        return false;
    } else {
        const auto bases = std::meta::bases_of(^^T, std::meta::access_context::unchecked());
        if(!bases.empty()) {
            return false;
        }
        const auto members =
            std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked());
        if(members.empty()) {
            return false;
        }
        for(std::meta::info m: members) {
            if(!std::meta::is_public(m) || !std::meta::has_identifier(m)) {
                return false;
            }
        }
        return true;
    }
}

template <typename T>
inline constexpr bool is_reflectable_struct_v = is_reflectable_struct_fn<T>();

template <typename T>
    requires is_reflectable_struct_v<T>
inline constexpr auto STRUCT_MEMBERS = std::define_static_array(
    std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()));

template <typename T>
consteval std::string_view type_display_name() noexcept {
    if constexpr(std::meta::has_identifier(^^T)) {
        constexpr std::string_view id = std::meta::identifier_of(^^T);
        return std::string_view{std::define_static_string(id), id.size()};
    } else if constexpr(std::meta::has_template_arguments(^^T)) {
        constexpr std::meta::info tmpl = std::meta::template_of(^^T);
        if constexpr(std::meta::has_identifier(tmpl)) {
            constexpr std::string_view id = std::meta::identifier_of(tmpl);
            return std::string_view{std::define_static_string(id), id.size()};
        } else {
            return "struct";
        }
    } else {
        return "struct";
    }
}

constexpr void format_cstr_preview(const char* value, FormatSink& out) noexcept {
    (void)::format_to(out, "{:p} (\"", static_cast<const void*>(value));
    size_t i = 0;
    for(; i < MAX_CSTR_PREVIEW && value[i] != '\0'; ++i) {
        const char ch = value[i];
        switch(ch) {
            case '\n': out.write("\\n"); break;
            case '\r': out.write("\\r"); break;
            case '\t': out.write("\\t"); break;
            case '\"': out.write("\\\""); break;
            case '\\': out.write("\\\\"); break;
            default:
                if(ascii::is_print(ch)) {
                    out.putc(ch);
                } else {
                    const auto byte = static_cast<uint8_t>(static_cast<unsigned char>(ch));
                    (void)::format_to(out, "\\x{:02x}", byte);
                }
                break;
        }
    }
    const bool truncated = (i == MAX_CSTR_PREVIEW && value[i] != '\0');
    out.putc('"');
    if(truncated) {
        out.write("...");
    }
    out.putc(')');
}

}  // namespace format_value_detail

// Format any value into `out` without copying `T` or allocating memory.
//
// Priority order:
//   1. `std::nullptr_t` -> `"nullptr"`
//   2. Pointers: `const char*`/`char*` safely print `"nullptr"` or
//      `0x... ("...")` (pointer address plus bounded, escaped C-string preview
//      up to `MAX_CSTR_PREVIEW` bytes); other object/void pointers print
//      `"nullptr"` or `{:p}` hex address.
//   3. Any `formattable<T>` type (scalars, strings, annotated enums, custom
//      `formatter<T>`) via its `formatter<T>` without copying `T`.
//   4. `std::byte` -> `"0x{:02x}"` hex byte.
//   5. Unannotated enums -> `"Name (raw)"` or `"<unknown>(raw)"`.
//   6. `std::optional<U>` -> `"nullopt"` or `"Some(...)"`.
//   7. `std::expected<U, E>` -> `"Ok()"` / `"Ok(...)"` / `"Err(...)"` (with
//      `uapi::err_name()` lookup when `E` is `int64_t`).
//   8. Plain structs/classes with all-public named non-static data members ->
//      `"TypeName{f1=v1, f2=v2}"` (capped at `MAX_STRUCT_FIELDS`).
//   9. Fallback -> `"<unprintable>"`.
template <typename T>
constexpr void format_value(const T& value, FormatSink& out, size_t depth = 0) noexcept {
    if(depth > MAX_FORMAT_DEPTH) {
        out.write("...");
        return;
    }

    using bare = std::remove_cvref_t<T>;

    if constexpr(std::same_as<bare, std::nullptr_t>) {
        out.write("nullptr");
    } else if constexpr(std::is_pointer_v<bare>) {
        if constexpr(std::same_as<bare, const char*> || std::same_as<bare, char*>) {
            if(value == nullptr) {
                out.write("nullptr");
            } else {
                format_value_detail::format_cstr_preview(value, out);
            }
        } else if constexpr(std::is_object_v<std::remove_pointer_t<bare>> ||
                            std::is_void_v<std::remove_pointer_t<bare>>) {
            if(value == nullptr) {
                out.write("nullptr");
            } else {
                (void)::format_to(out, "{:p}", static_cast<const void*>(value));
            }
        } else {
            if(value == nullptr) {
                out.write("nullptr");
            } else {
                out.write("<fn>");
            }
        }
    } else if constexpr(formattable<bare>) {
        formatter<bare> fmt{};
        if(fmt.parse("")) {
            fmt.format(value, out);
        } else {
            out.write("<unprintable>");
        }
    } else if constexpr(std::same_as<bare, std::byte>) {
        (void)::format_to(out, "0x{:02x}", std::to_integer<uint8_t>(value));
    } else if constexpr(std::is_enum_v<bare>) {
        const auto name = enum_name(value);
        const auto raw = std::to_underlying(value);
        using underlying = std::underlying_type_t<bare>;
        if(name.has_value()) {
            out.write(*name);
            out.write(" (");
            if constexpr(std::same_as<underlying, bool>) {
                (void)::format_to(out, "{}", raw);
            } else {
                (void)::format_to(out, "{:d}", raw);
            }
            out.putc(')');
        } else {
            out.write("<unknown>(");
            if constexpr(std::same_as<underlying, bool>) {
                (void)::format_to(out, "{}", raw);
            } else {
                (void)::format_to(out, "{:d}", raw);
            }
            out.putc(')');
        }
    } else if constexpr(format_value_detail::is_optional_v<bare>) {
        if(!value.has_value()) {
            out.write("nullopt");
        } else {
            out.write("Some(");
            format_value(*value, out, depth + 1);
            out.putc(')');
        }
    } else if constexpr(format_value_detail::is_expected_v<bare>) {
        if(value.has_value()) {
            if constexpr(std::is_void_v<typename bare::value_type>) {
                out.write("Ok()");
            } else {
                out.write("Ok(");
                format_value(*value, out, depth + 1);
                out.putc(')');
            }
        } else {
            using err_t = std::remove_cvref_t<typename bare::error_type>;
            if constexpr(std::same_as<err_t, int64_t>) {
                if(const auto name = uapi::err_name(value.error()); name.has_value()) {
                    (void)::format_to(out, "Err({} ({}))", *name, value.error());
                    return;
                }
            }
            out.write("Err(");
            format_value(value.error(), out, depth + 1);
            out.putc(')');
        }
    } else if constexpr(format_value_detail::is_reflectable_struct_v<bare>) {
        out.write(format_value_detail::type_display_name<bare>());
        out.putc('{');
        size_t printed = 0;
        template for(constexpr std::meta::info m: format_value_detail::STRUCT_MEMBERS<bare>) {
            if(printed < MAX_STRUCT_FIELDS) {
                if(printed > 0) {
                    out.write(", ");
                }
                constexpr std::string_view fname = std::meta::identifier_of(m);
                out.write(std::string_view{std::define_static_string(fname), fname.size()});
                out.putc('=');
                format_value(value.[:m:], out, depth + 1);
                ++printed;
            }
        }
        if constexpr(format_value_detail::STRUCT_MEMBERS<bare>.size() > MAX_STRUCT_FIELDS) {
            out.write(", ...");
        }
        out.putc('}');
    } else {
        out.write("<unprintable>");
    }
}

// Non-owning wrapper adapting any `const T&` to `util/format.h`'s `formatter`
// protocol without copying `T`.
template <typename T>
class ValueFormat {
public:
    constexpr explicit ValueFormat(const T& value) noexcept : m_ptr(__builtin_addressof(value)) {}

    [[nodiscard]] constexpr const T& value() const noexcept {
        return *m_ptr;
    }

private:
    const T* m_ptr;
};

template <typename T>
ValueFormat(const T&) -> ValueFormat<T>;

// Compare two byte spans. Returns `true` when identical (writing nothing).
// When different, writes a concise diff reporting the first mismatching offset
// and hex bytes (and length mismatch when sizes differ) and returns `false`.
[[nodiscard]] constexpr bool format_bytes_diff(std::span<const std::byte> lhs,
                                               std::span<const std::byte> rhs,
                                               FormatSink& out) noexcept {
    const size_t min_len = lhs.size() < rhs.size() ? lhs.size() : rhs.size();
    for(size_t i = 0; i < min_len; ++i) {
        if(lhs[i] != rhs[i]) {
            const uint8_t l = std::to_integer<uint8_t>(lhs[i]);
            const uint8_t r = std::to_integer<uint8_t>(rhs[i]);
            if(lhs.size() == rhs.size()) {
                (void)::format_to(out,
                                  "mismatch at offset {} (len {}): lhs=0x{:02x}, rhs=0x{:02x}",
                                  i,
                                  lhs.size(),
                                  l,
                                  r);
            } else {
                (void)::format_to(
                    out,
                    "size mismatch (lhs={}, rhs={}), first diff at offset {}: lhs=0x{:02x}, rhs=0x{:02x}",
                    lhs.size(),
                    rhs.size(),
                    i,
                    l,
                    r);
            }
            return false;
        }
    }

    if(lhs.size() != rhs.size()) {
        (void)::format_to(out,
                          "size mismatch (lhs={}, rhs={}), prefix matches up to offset {}",
                          lhs.size(),
                          rhs.size(),
                          min_len);
        return false;
    }

    return true;
}

namespace detail {

// Standard signed/unsigned integer types accepted by `std::cmp_*` (excludes
// `bool` and character types per C++20 [utility.intcmp]).
template <typename T>
concept safe_int_cmp_type =
    std::integral<std::remove_cvref_t<T>> && !std::same_as<std::remove_cvref_t<T>, bool> &&
    !std::same_as<std::remove_cvref_t<T>, char> && !std::same_as<std::remove_cvref_t<T>, char8_t> &&
    !std::same_as<std::remove_cvref_t<T>, char16_t> &&
    !std::same_as<std::remove_cvref_t<T>, char32_t> &&
    !std::same_as<std::remove_cvref_t<T>, wchar_t>;

template <typename L, typename R>
[[nodiscard]] constexpr bool cmp_eq(const L& lhs, const R& rhs) noexcept {
    if constexpr(safe_int_cmp_type<L> && safe_int_cmp_type<R>) {
        return std::cmp_equal(lhs, rhs);
    } else {
        return lhs == rhs;
    }
}

template <typename L, typename R>
[[nodiscard]] constexpr bool cmp_ne(const L& lhs, const R& rhs) noexcept {
    if constexpr(safe_int_cmp_type<L> && safe_int_cmp_type<R>) {
        return std::cmp_not_equal(lhs, rhs);
    } else {
        return lhs != rhs;
    }
}

template <typename L, typename R>
[[nodiscard]] constexpr bool cmp_lt(const L& lhs, const R& rhs) noexcept {
    if constexpr(safe_int_cmp_type<L> && safe_int_cmp_type<R>) {
        return std::cmp_less(lhs, rhs);
    } else {
        return lhs < rhs;
    }
}

template <typename L, typename R>
[[nodiscard]] constexpr bool cmp_le(const L& lhs, const R& rhs) noexcept {
    if constexpr(safe_int_cmp_type<L> && safe_int_cmp_type<R>) {
        return std::cmp_less_equal(lhs, rhs);
    } else {
        return lhs <= rhs;
    }
}

template <typename L, typename R>
[[nodiscard]] constexpr bool cmp_gt(const L& lhs, const R& rhs) noexcept {
    if constexpr(safe_int_cmp_type<L> && safe_int_cmp_type<R>) {
        return std::cmp_greater(lhs, rhs);
    } else {
        return lhs > rhs;
    }
}

template <typename L, typename R>
[[nodiscard]] constexpr bool cmp_ge(const L& lhs, const R& rhs) noexcept {
    if constexpr(safe_int_cmp_type<L> && safe_int_cmp_type<R>) {
        return std::cmp_greater_equal(lhs, rhs);
    } else {
        return lhs >= rhs;
    }
}

}  // namespace detail

}  // namespace ktest

template <typename T>
struct formatter<ktest::ValueFormat<T>> {
    constexpr bool parse(std::string_view spec) noexcept {
        return spec.empty();
    }

    constexpr void format(const ktest::ValueFormat<T>& wrapped, FormatSink& out) const noexcept {
        ktest::format_value(wrapped.value(), out);
    }
};
