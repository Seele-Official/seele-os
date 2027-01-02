#pragma once

// Structural C++26 annotation payloads for KTest v2 suites and test cases.
//
// Annotations store fixed-capacity character arrays (no pointers) so values
// attached via `[[= ktest::...]]` satisfy C++26 constant-reflection
// requirements directly.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "util/enum.h"

namespace ktest {

// Maximum number of `[[= ktest::tag{...}]]` annotations permitted per case.
inline constexpr size_t MAX_TAGS = 4;

// Bitmask of kernel resource categories a test case is explicitly permitted to
// leak across execution.
enum class[[= enum_bitmask{}]][[= enum_format{}]] LeakKind : uint32_t {
    None = 0,
    Pages = 1u << 0,
    Heap = 1u << 1,
    KStacks = 1u << 2,
    Procs = 1u << 3,
    Threads = 1u << 4,
    All = 0x1fu,
};

// Marks a suite member function as a single-hart test case.
struct test_tag {};

inline constexpr test_tag test{};

// Marks a suite member function as an SMP test case run across online harts.
struct smp_tag {};

inline constexpr smp_tag smp{};

// Overrides the reflected suite name on a suite struct (defaults to the C++
// type identifier).
struct suite {
    static constexpr size_t MAX_LEN = 64;

    char data[MAX_LEN]{};
    size_t len = 0;

    template <size_t N>
    consteval suite(const char (&str)[N]) noexcept : len(N - 1) {
        static_assert(N > 1, "ktest::suite name must not be empty");
        static_assert(N - 1 <= MAX_LEN, "ktest::suite name exceeds MAX_LEN");
        for(size_t i = 0; i < N - 1; ++i) {
            this->data[i] = str[i];
        }
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view{this->data, this->len};
    }
};

// Overrides the reflected test case name on a test method (defaults to the C++
// method identifier).
struct name {
    static constexpr size_t MAX_LEN = 64;

    char data[MAX_LEN]{};
    size_t len = 0;

    template <size_t N>
    consteval name(const char (&str)[N]) noexcept : len(N - 1) {
        static_assert(N > 1, "ktest::name must not be empty");
        static_assert(N - 1 <= MAX_LEN, "ktest::name exceeds MAX_LEN");
        for(size_t i = 0; i < N - 1; ++i) {
            this->data[i] = str[i];
        }
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view{this->data, this->len};
    }
};

// Minimum number of online harts required to run an `[[= ktest::smp]]` case.
struct min_harts {
    uint16_t count = 1;
};

// Per-case timeout override in milliseconds (0 uses the runner default).
// Enforced on SMP barriers and worker-join in the kernel, and communicated via
// `[ RUN  ] ... (timeout=N ms)` to the QEMU CLI watchdog for both single-hart
// and SMP runs.
struct timeout_ms {
    uint32_t value = 0;
};

// Repeatable filter tag attached to a test case (up to `MAX_TAGS` per case).
struct tag {
    static constexpr size_t MAX_LEN = 32;

    char data[MAX_LEN]{};
    size_t len = 0;

    template <size_t N>
    consteval tag(const char (&str)[N]) noexcept : len(N - 1) {
        static_assert(N > 1, "ktest::tag must not be empty");
        static_assert(N - 1 <= MAX_LEN, "ktest::tag exceeds MAX_LEN");
        for(size_t i = 0; i < N - 1; ++i) {
            this->data[i] = str[i];
        }
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view{this->data, this->len};
    }
};

// Permits specific kernel resource leaks for cases that intentionally retain
// allocations (defaults to `LeakKind::All` when written `allow_leak{}`).
struct allow_leak {
    LeakKind mask = LeakKind::All;
};

// Disables a test case with an optional human-readable reason (defaults to
// `"disabled"`).
struct disabled {
    static constexpr size_t MAX_LEN = 96;

    char data[MAX_LEN]{};
    size_t len = 0;

    consteval disabled() noexcept : disabled("disabled") {}

    template <size_t N>
    consteval disabled(const char (&str)[N]) noexcept : len(N - 1) {
        static_assert(N > 0, "ktest::disabled reason must be NUL-terminated");
        static_assert(N - 1 <= MAX_LEN, "ktest::disabled reason exceeds MAX_LEN");
        for(size_t i = 0; i < N - 1; ++i) {
            this->data[i] = str[i];
        }
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view{this->data, this->len};
    }
};

}  // namespace ktest
