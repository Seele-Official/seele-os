#pragma once

// Fixed-capacity, always-NUL-terminated freestanding byte string.
//
// Stores characters inline with no dynamic allocation, exceptions, or RTTI so
// the same header builds for both the host test harness and the RV64GC kernel.

#include <array>
#include <cstddef>
#include <span>
#include <string_view>

#include "util/assert.h"

template <std::size_t Capacity>
class FixedString {
public:
    static constexpr std::size_t CAPACITY = Capacity;

    constexpr FixedString() noexcept = default;

    // Construct from `text`. Precondition: `text.size() <= Capacity`.
    constexpr explicit FixedString(std::string_view text) noexcept {
        SEELE_ASSERT(text.size() <= Capacity, "FixedString: initializer exceeds capacity");
        for(std::size_t i = 0; i < text.size(); ++i) {
            m_buf[i] = text[i];
        }
        m_buf[text.size()] = '\0';
        m_len = text.size();
    }

    // Replace contents with `text`, or return false (leaving contents
    // unchanged) if `text.size() > Capacity`.
    [[nodiscard]] constexpr bool assign(std::string_view text) noexcept {
        if(text.size() > Capacity) {
            return false;
        }
        for(std::size_t i = 0; i < text.size(); ++i) {
            m_buf[i] = text[i];
        }
        m_buf[text.size()] = '\0';
        m_len = text.size();
        return true;
    }

    // Append `text`, or return false (leaving contents unchanged) if the
    // result would exceed `Capacity`.
    [[nodiscard]] constexpr bool append(std::string_view text) noexcept {
        if(text.size() > Capacity - m_len) {
            return false;
        }
        for(std::size_t i = 0; i < text.size(); ++i) {
            m_buf[m_len + i] = text[i];
        }
        m_len += text.size();
        m_buf[m_len] = '\0';
        return true;
    }

    // Append a single byte, or return false if already at `Capacity`.
    [[nodiscard]] constexpr bool push_back(char ch) noexcept {
        if(m_len >= Capacity) {
            return false;
        }
        m_buf[m_len++] = ch;
        m_buf[m_len] = '\0';
        return true;
    }

    // Expose `count` writable bytes (`count <= Capacity`) to `op(std::span<char>)`
    // and commit its returned final length (`<= count`), NUL-terminating the
    // string. Returns false without invoking `op` if `count > Capacity`.
    template <typename Fn>
    [[nodiscard]] constexpr bool resize_and_overwrite(std::size_t count, Fn&& op) noexcept {
        if(count > Capacity) {
            return false;
        }
        const std::size_t new_len =
            static_cast<std::size_t>(op(std::span<char>{m_buf.data(), count}));
        SEELE_ASSERT(new_len <= count, "FixedString::resize_and_overwrite: length exceeds count");
        m_buf[new_len] = '\0';
        m_len = new_len;
        return true;
    }

    // Remove the trailing byte. Precondition: `!empty()`.
    constexpr void pop_back() noexcept {
        SEELE_ASSERT(m_len > 0, "FixedString::pop_back() on empty string");
        m_buf[--m_len] = '\0';
    }

    // Shrink length to `new_len`. Precondition: `new_len <= size()`.
    constexpr void truncate(std::size_t new_len) noexcept {
        SEELE_ASSERT(new_len <= m_len, "FixedString::truncate() past size");
        m_len = new_len;
        m_buf[m_len] = '\0';
    }

    constexpr void clear() noexcept {
        m_len = 0;
        m_buf[0] = '\0';
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view{m_buf.data(), m_len};
    }

    constexpr operator std::string_view() const noexcept {
        return view();
    }

    [[nodiscard]] constexpr const char* data() const noexcept {
        return m_buf.data();
    }

    [[nodiscard]] constexpr const char* c_str() const noexcept {
        return m_buf.data();
    }

    [[nodiscard]] constexpr char operator[] (std::size_t i) const noexcept {
        SEELE_DASSERT(i < m_len, "FixedString: index out of range");
        return m_buf[i];
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return m_len;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return Capacity;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return m_len == 0;
    }

    [[nodiscard]] friend constexpr bool operator== (const FixedString& lhs,
                                                    const FixedString& rhs) noexcept {
        return lhs.view() == rhs.view();
    }

    [[nodiscard]] friend constexpr bool operator== (const FixedString& lhs,
                                                    std::string_view rhs) noexcept {
        return lhs.view() == rhs;
    }

private:
    std::array<char, Capacity + 1> m_buf{};
    std::size_t m_len = 0;
};
