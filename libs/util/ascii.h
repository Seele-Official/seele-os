#pragma once

// Freestanding constexpr ASCII character classification, case conversion,
// case-insensitive comparison, whitespace trimming, digit <-> char conversion,
// and base-2..36 integer parsing.
//
// Zero dynamic allocation, no exceptions, no RTTI, no `<cctype>` / `<charconv>`
// runtime dependencies, and no internal `util/*` dependencies so leaf headers
// (including `util/format.h` and `util/path.h`), kernel modules, user programs,
// host tests, and host tools can all share a single implementation.
//
// All predicates take `char` directly and convert through `unsigned char` where
// needed, avoiding `<cctype>`'s undefined behavior on negative `char` values.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string_view>
#include <type_traits>

namespace ascii {

// -----------------------------------------------------------------------------
// Character classification
// -----------------------------------------------------------------------------

[[nodiscard]] constexpr bool is_ascii(char ch) noexcept {
    return static_cast<unsigned char>(ch) <= 0x7FU;
}

[[nodiscard]] constexpr bool is_cntrl(char ch) noexcept {
    const auto u = static_cast<unsigned char>(ch);
    return u <= 0x1FU || u == 0x7FU;
}

[[nodiscard]] constexpr bool is_print(char ch) noexcept {
    const auto u = static_cast<unsigned char>(ch);
    return u >= 0x20U && u <= 0x7EU;
}

[[nodiscard]] constexpr bool is_graph(char ch) noexcept {
    const auto u = static_cast<unsigned char>(ch);
    return u >= 0x21U && u <= 0x7EU;
}

[[nodiscard]] constexpr bool is_blank(char ch) noexcept {
    return ch == ' ' || ch == '\t';
}

[[nodiscard]] constexpr bool is_space(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

[[nodiscard]] constexpr bool is_digit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

[[nodiscard]] constexpr bool is_lower(char ch) noexcept {
    return ch >= 'a' && ch <= 'z';
}

[[nodiscard]] constexpr bool is_upper(char ch) noexcept {
    return ch >= 'A' && ch <= 'Z';
}

[[nodiscard]] constexpr bool is_alpha(char ch) noexcept {
    return is_lower(ch) || is_upper(ch);
}

[[nodiscard]] constexpr bool is_alnum(char ch) noexcept {
    return is_alpha(ch) || is_digit(ch);
}

[[nodiscard]] constexpr bool is_xdigit(char ch) noexcept {
    return is_digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

// -----------------------------------------------------------------------------
// Case conversion & case-insensitive comparison
// -----------------------------------------------------------------------------

[[nodiscard]] constexpr char to_lower(char ch) noexcept {
    return is_upper(ch) ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] constexpr char to_upper(char ch) noexcept {
    return is_lower(ch) ? static_cast<char>(ch - ('a' - 'A')) : ch;
}

[[nodiscard]] constexpr bool iequals(std::string_view a, std::string_view b) noexcept {
    if(a.size() != b.size()) {
        return false;
    }
    for(std::size_t i = 0; i < a.size(); ++i) {
        if(to_lower(a[i]) != to_lower(b[i])) {
            return false;
        }
    }
    return true;
}

// Lexicographical ASCII case-insensitive comparison (unsigned-byte ordering
// after folding ASCII uppercase to lowercase). Returns <0, 0, or >0.
[[nodiscard]] constexpr int icompare(std::string_view a, std::string_view b) noexcept {
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    for(std::size_t i = 0; i < n; ++i) {
        const auto ca = static_cast<unsigned char>(to_lower(a[i]));
        const auto cb = static_cast<unsigned char>(to_lower(b[i]));
        if(ca != cb) {
            return ca < cb ? -1 : 1;
        }
    }
    if(a.size() != b.size()) {
        return a.size() < b.size() ? -1 : 1;
    }
    return 0;
}

// -----------------------------------------------------------------------------
// Whitespace trimming (non-throwing; avoids std::string_view::substr)
// -----------------------------------------------------------------------------

[[nodiscard]] constexpr std::string_view trim_left(std::string_view text) noexcept {
    std::size_t i = 0;
    while(i < text.size() && is_space(text[i])) {
        ++i;
    }
    return i == text.size() ? std::string_view{}
                            : std::string_view{text.data() + i, text.size() - i};
}

[[nodiscard]] constexpr std::string_view trim_right(std::string_view text) noexcept {
    std::size_t len = text.size();
    while(len > 0 && is_space(text[len - 1])) {
        --len;
    }
    return len == 0 ? std::string_view{} : std::string_view{text.data(), len};
}

[[nodiscard]] constexpr std::string_view trim(std::string_view text) noexcept {
    return trim_right(trim_left(text));
}

// -----------------------------------------------------------------------------
// Digit <-> character conversion
// -----------------------------------------------------------------------------

inline constexpr unsigned MIN_BASE = 2;
inline constexpr unsigned MAX_BASE = 36;

inline constexpr std::string_view LOWER_DIGITS = "0123456789abcdefghijklmnopqrstuvwxyz";
inline constexpr std::string_view UPPER_DIGITS = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";

// Convert an ASCII digit character to its numeric value in `[0, base)`, or
// `std::nullopt` if `base` is outside `[2, 36]` or `ch` is not a valid digit
// in `base`. Case-insensitive for bases > 10.
[[nodiscard]] constexpr std::optional<uint8_t> digit_value(char ch, unsigned base = 10) noexcept {
    if(base < MIN_BASE || base > MAX_BASE) {
        return std::nullopt;
    }

    uint8_t value = 0;
    if(is_digit(ch)) {
        value = static_cast<uint8_t>(ch - '0');
    } else if(is_lower(ch)) {
        value = static_cast<uint8_t>(ch - 'a' + 10);
    } else if(is_upper(ch)) {
        value = static_cast<uint8_t>(ch - 'A' + 10);
    } else {
        return std::nullopt;
    }

    if(value >= base) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] constexpr std::optional<uint8_t> hex_value(char ch) noexcept {
    return digit_value(ch, 16);
}

// Convert a digit value in `[0, 35]` to its ASCII character (`'0'..'9'`,
// `'a'..'z'` or `'A'..'Z'`). Returns `'\0'` if `value >= 36`.
[[nodiscard]] constexpr char to_digit(uint8_t value, bool uppercase = false) noexcept {
    if(value >= MAX_BASE) {
        return '\0';
    }
    return (uppercase ? UPPER_DIGITS : LOWER_DIGITS)[value];
}

// -----------------------------------------------------------------------------
// Integer parsing (freestanding base-2..36 replacement for std::from_chars)
// -----------------------------------------------------------------------------

// Standard signed or unsigned integer types: excludes `bool` and character
// types (`char`, `wchar_t`, `char8_t`, `char16_t`, `char32_t`), while keeping
// `signed char` (`int8_t`) and `unsigned char` (`uint8_t`).
template <typename T>
concept integer =
    std::same_as<T, signed char> || std::same_as<T, short> || std::same_as<T, int> ||
    std::same_as<T, long> || std::same_as<T, long long> || std::same_as<T, unsigned char> ||
    std::same_as<T, unsigned short> || std::same_as<T, unsigned int> ||
    std::same_as<T, unsigned long> || std::same_as<T, unsigned long long>;

enum class ParseError : uint8_t {
    InvalidBase,
    Empty,
    InvalidChar,
    Overflow,
};

template <integer T>
struct parse_result {
    T value{};
    std::size_t consumed = 0;
};

// Parse a leading base-`base` integer prefix from `text` without skipping
// whitespace or accepting `'+'` / radix prefixes (`"0x"`, `"0b"`).
//
// - `base` must be in `[2, 36]`; otherwise returns `ParseError::InvalidBase`.
// - Signed `T` accepts a single leading `'-'` followed by at least one digit;
//   unsigned `T` rejects `'-'`.
// - Stops at the first character that is not a valid digit in `base`. If any
//   digit in the leading run overflows `T`, returns `ParseError::Overflow`.
// - On success returns `{value, consumed}` with `consumed >= 1`.
template <integer T>
[[nodiscard]] constexpr std::expected<parse_result<T>, ParseError>
    parse_int_prefix(std::string_view text, unsigned base = 10) noexcept {
    if(base < MIN_BASE || base > MAX_BASE) {
        return std::unexpected(ParseError::InvalidBase);
    }
    if(text.empty()) {
        return std::unexpected(ParseError::Empty);
    }

    using U = std::make_unsigned_t<T>;
    std::size_t pos = 0;
    bool negative = false;
    if constexpr(std::is_signed_v<T>) {
        if(text[0] == '-') {
            negative = true;
            pos = 1;
        }
    }

    if(pos >= text.size() || !digit_value(text[pos], base).has_value()) {
        return std::unexpected(ParseError::InvalidChar);
    }

    U limit = static_cast<U>(std::numeric_limits<T>::max());
    if constexpr(std::is_signed_v<T>) {
        if(negative) {
            // In two's complement, `|min| == max + 1` fits in `U`.
            limit = static_cast<U>(limit + U{1});
        }
    }
    const U ubase = static_cast<U>(base);

    U mag = 0;
    while(pos < text.size()) {
        const std::optional<uint8_t> digit = digit_value(text[pos], base);
        if(!digit) {
            break;
        }
        const U d = static_cast<U>(*digit);
        // Every standard integer type has `limit >= 127 >= MAX_BASE - 1 (35)`,
        // so `limit - d` never underflows.
        if(mag > static_cast<U>((limit - d) / ubase)) {
            return std::unexpected(ParseError::Overflow);
        }
        mag = static_cast<U>(mag * ubase + d);
        ++pos;
    }

    T value{};
    if constexpr(std::is_signed_v<T>) {
        value = negative ? static_cast<T>(static_cast<U>(U{0} - mag)) : static_cast<T>(mag);
    } else {
        value = mag;
    }
    return parse_result<T>{.value = value, .consumed = pos};
}

// Parse the entire `text` as a base-`base` integer (no leading/trailing
// whitespace or extra characters). Returns `std::nullopt` on any error.
template <integer T>
[[nodiscard]] constexpr std::optional<T> parse_int(std::string_view text,
                                                   unsigned base = 10) noexcept {
    const auto parsed = parse_int_prefix<T>(text, base);
    if(!parsed || parsed->consumed != text.size()) {
        return std::nullopt;
    }
    return parsed->value;
}

}  // namespace ascii
