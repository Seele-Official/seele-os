#pragma once

#include <cstddef>
#include <string_view>

// Compile-time string used to build CSR instruction templates.
//
// N counts the terminating '\0', so size() is N - 1. The type is structural
// (all members public, nothing but a char array), which is what lets GCC
// accept a constexpr StaticString as the template of an extended `asm`
// statement: the operand must be a string literal or a constexpr object with
// `size` and `data` members.
template <size_t N>
struct StaticString {
    static_assert(N > 0, "StaticString must be non-empty");
    char m_data[N]{};

    // Zero-initialised: the result of a concatenation must stay NUL
    // terminated even if a caller forgets to write the terminator.
    constexpr StaticString() noexcept = default;

    consteval StaticString(const char (&str)[N]) noexcept {
        for(size_t i = 0; i < N; ++i) {
            m_data[i] = str[i];
        }
    }

    constexpr const char* data() const noexcept {
        return m_data;
    }

    constexpr char* data() noexcept {
        return m_data;
    }

    constexpr size_t size() const noexcept {
        return N - 1;
    }

    constexpr char& operator[] (size_t i) noexcept {
        return m_data[i];
    }

    constexpr const char& operator[] (size_t i) const noexcept {
        return m_data[i];
    }

    constexpr operator std::string_view() const noexcept {
        return std::string_view(m_data, N - 1);
    }

    template <size_t M>
    consteval StaticString<N + M - 1> operator+ (const StaticString<M>& other) const noexcept {
        StaticString<N + M - 1> result;
        for(size_t i = 0; i < N - 1; ++i) {
            result[i] = m_data[i];
        }
        for(size_t i = 0; i < M; ++i) {
            result[N - 1 + i] = other.m_data[i];
        }
        return result;
    }

    template <size_t M>
    consteval StaticString<N + M - 1> operator+ (const char (&str)[M]) const noexcept {
        return *this + StaticString<M>{str};
    }
};

namespace static_str_detail {

// Compile-time diagnostic hooks: declared but intentionally undefined so any
// call inside a consteval context fails compilation naming the broken rule.
[[noreturn]] void error_unmatched_left_brace();
[[noreturn]] void error_unmatched_right_brace();
[[noreturn]] void error_unsupported_specifier();
[[noreturn]] void error_wrong_number_of_placeholders();

// Clamp the literal remainder to >= 1 so an invalid call with too many
// arguments still instantiates `StaticString` and reports the placeholder-count
// error cleanly instead of failing the N > 0 static_assert.
template <size_t N, size_t... Ns>
constexpr size_t FORMATTED_CAPACITY =
    (N > 2 * sizeof...(Ns) ? N - 2 * sizeof...(Ns) : 1) + (0 + ... + (Ns - 1));

}  // namespace static_str_detail

// Compile-time formatting: each plain "{}" is replaced by the next argument
// string, left to right (no format specifiers and no brace escapes). Validation
// and substitution happen in a single consteval pass, returning an exactly
// sized StaticString.
template <size_t N, size_t... Ns>
consteval auto format_staticstr(const char (&fmt)[N], const StaticString<Ns>&... args) noexcept {
    StaticString<static_str_detail::FORMATTED_CAPACITY<N, Ns...>> result;
    const std::string_view values[] = {std::string_view(args)..., std::string_view{}};
    size_t argument = 0;
    size_t out = 0;

    for(size_t i = 0; i < N - 1;) {
        if(fmt[i] == '{') {
            if(i + 1 >= N - 1) {
                static_str_detail::error_unmatched_left_brace();
            }
            if(fmt[i + 1] != '}') {
                size_t end = i + 1;
                while(end < N - 1 && fmt[end] != '}' && fmt[end] != '{') {
                    ++end;
                }
                if(end < N - 1 && fmt[end] == '}') {
                    static_str_detail::error_unsupported_specifier();
                }
                static_str_detail::error_unmatched_left_brace();
            }
            if(argument >= sizeof...(Ns)) {
                static_str_detail::error_wrong_number_of_placeholders();
            }
            for(char value: values[argument]) {
                if(out < result.size()) {
                    result[out] = value;
                }
                ++out;
            }
            ++argument;
            i += 2;
        } else if(fmt[i] == '}') {
            static_str_detail::error_unmatched_right_brace();
        } else {
            if(out < result.size()) {
                result[out] = fmt[i];
            }
            ++out;
            ++i;
        }
    }

    if(argument != sizeof...(Ns)) {
        static_str_detail::error_wrong_number_of_placeholders();
    }

    return result;
}
