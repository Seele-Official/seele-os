#pragma once

#include <cstddef>
#include <meta>
#include <string>
#include <string_view>

#include "util/format.h"

// Compile-time string view backed by static NUL-terminated storage promoted
// with C++26 `std::define_static_string`.
//
// Stores public `m_data` and `m_size` rather than a `std::string_view` member
// because `std::string_view` is non-structural (private fields), whereas a
// structural `StaticString` can be used as a non-type template parameter (e.g.
// `csr_register<StaticString{"sstatus"}>`) and as the template operand of an
// extended `asm` statement via `size()` and `data()`.
struct StaticString {
    const char* m_data = "";
    size_t m_size = 0;

    constexpr StaticString() noexcept = default;

    consteval StaticString(std::string_view sv) noexcept :
        m_data(std::define_static_string(sv)), m_size(sv.size()) {}

    [[nodiscard]] constexpr const char* data() const noexcept {
        return m_data;
    }

    [[nodiscard]] constexpr const char* c_str() const noexcept {
        return m_data;
    }

    [[nodiscard]] constexpr size_t size() const noexcept {
        return m_size;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return m_size == 0;
    }

    [[nodiscard]] constexpr char operator[] (size_t i) const noexcept {
        return m_data[i];
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view{m_data, m_size};
    }

    constexpr operator std::string_view() const noexcept {
        return view();
    }

    [[nodiscard]] friend constexpr bool operator== (StaticString lhs, StaticString rhs) noexcept {
        return lhs.view() == rhs.view();
    }

    [[nodiscard]] friend constexpr bool operator== (StaticString lhs,
                                                    std::string_view rhs) noexcept {
        return lhs.view() == rhs;
    }

    friend consteval StaticString operator+ (StaticString lhs, StaticString rhs) noexcept;
    friend consteval StaticString operator+ (StaticString lhs, std::string_view rhs) noexcept;
    friend consteval StaticString operator+ (std::string_view lhs, StaticString rhs) noexcept;
};

namespace static_str_detail {

[[nodiscard]] consteval StaticString concat(std::string_view lhs, std::string_view rhs) noexcept {
    std::string buffer;
    buffer.reserve(lhs.size() + rhs.size());
    buffer.append(lhs);
    buffer.append(rhs);
    return {buffer};
}

}  // namespace static_str_detail

[[nodiscard]] consteval StaticString operator+ (StaticString lhs, StaticString rhs) noexcept {
    return static_str_detail::concat(lhs.view(), rhs.view());
}

[[nodiscard]] consteval StaticString operator+ (StaticString lhs, std::string_view rhs) noexcept {
    return static_str_detail::concat(lhs.view(), rhs);
}

[[nodiscard]] consteval StaticString operator+ (std::string_view lhs, StaticString rhs) noexcept {
    return static_str_detail::concat(lhs, rhs.view());
}

// Compile-time formatting reusing the `util/format.h` grammar, validation, and
// engine. Returns a `StaticString` backed by static NUL-terminated storage.
template <typename... Args>
[[nodiscard]] consteval StaticString format_staticstr(format_string<Args...> fmt,
                                                      Args&&... args) noexcept {
    struct StringSink final : public FormatSink {
        std::string out;

        constexpr void write(std::string_view text) noexcept override {
            if consteval {
                // Append byte-by-byte: libstdc++'s basic_string::_M_mutate tests
                // `__s != nullptr`, which GCC 16 rejects in constant evaluation
                // for pointers returned by std::define_static_string.
                // Guarded by `if consteval` so GCC devirtualization/vtable
                // emission never pulls `std::string` allocation
                // (`std::terminate`) into freestanding runtime objects.
                for(char c: text) {
                    out.push_back(c);
                }
            }
        }
    };

    StringSink sink;
    (void)::vformat_to(sink, fmt.get(), ::make_format_args(args...));
    return StaticString{std::string_view{sink.out}};
}
