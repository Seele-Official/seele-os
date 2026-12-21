#pragma once

// Shared runtime assertion macros for kernel, user-space, and host-test builds.
//
// In host test builds (`SEELE_HOST` defined), failed assertions format directly
// to `stderr` and call `std::abort()` so GoogleTest death tests work without
// separate panic stubs. In freestanding builds, `debug::vassert_fail()` is
// provided by the runtime (`src/kernel/panic.cc` in the kernel,
// `src/user/crt/runtime.cc` in user executables).

#include <source_location>
#include <string_view>

#ifdef SEELE_HOST
#include <cstdio>
#include <cstdlib>
#endif

#include "util/format.h"

namespace debug {

#ifdef SEELE_HOST
// Host-build assertion failure handler: prints to stderr and aborts so
// `EXPECT_DEATH` can match the formatted message in a forked child process.
[[noreturn]] inline void vassert_fail(std::source_location location,
                                      const char* condition,
                                      std::string_view fmt,
                                      format_args args) noexcept {
    class StderrSink final : public FormatSink {
    public:
        void write(std::string_view text) noexcept override {
            if(!text.empty()) {
                (void)std::fwrite(text.data(), 1, text.size(), stderr);
            }
        }
    };

    StderrSink sink;
    ::format_to(sink,
                "assertion failed at {}:{}: {}",
                location.file_name(),
                location.line(),
                condition != nullptr ? condition : "(null)");
    if(!fmt.empty()) {
        sink.write(": ");
        ::vformat_to(sink, fmt, args);
    }
    sink.putc('\n');
    std::fflush(stderr);
    std::abort();
}
#else
// Freestanding runtime entry point behind SEELE_ASSERT / SEELE_DASSERT.
// `fmt` is empty when the assertion carries no message.
[[noreturn]] void vassert_fail(std::source_location location,
                               const char* condition,
                               std::string_view fmt,
                               format_args args) noexcept;
#endif

template <typename... Args>
[[noreturn]] void assert_fail(std::source_location location,
                              const char* condition,
                              format_string<Args...> fmt,
                              Args&&... args) noexcept {
    vassert_fail(location, condition, fmt.get(), ::make_format_args(args...));
}

[[noreturn]] inline void assert_fail(std::source_location location,
                                     const char* condition) noexcept {
    vassert_fail(location, condition, {}, format_args{});
}

}  // namespace debug

// Assert an invariant that must hold in every build. A failed check reports the
// expression, the source position, and the optional formatted message, then
// terminates via debug::vassert_fail().
//
// The condition is evaluated exactly once and is never compiled out: unlike
// <cassert>, this does not follow NDEBUG. Use SEELE_DASSERT for checks that are
// too hot or too expensive to keep in a release build.
//
// The optional message uses the util/format.h grammar:
//
//     SEELE_ASSERT(head != nullptr);
//     SEELE_ASSERT(length <= capacity, "length={} capacity={}", length, capacity);
//
// A condition containing a top-level comma, e.g. std::is_same_v<A, B>, has to
// be parenthesised: SEELE_ASSERT((std::is_same_v<A, B>)). Without the extra
// parentheses the comma splits the macro arguments and the second half is
// parsed as a message.
//
// SEELE_ASSERT_AT / SEELE_DASSERT_AT take an explicit std::source_location so
// helper functions can attribute a contract violation to their caller.
#define SEELE_ASSERT_AT(location, condition, ...)                                                  \
    do {                                                                                           \
        if(!(condition)) {                                                                         \
            ::debug::assert_fail((location), #condition __VA_OPT__(, ) __VA_ARGS__);               \
        }                                                                                          \
    } while(false)

#define SEELE_ASSERT(condition, ...)                                                               \
    SEELE_ASSERT_AT(std::source_location::current(), condition __VA_OPT__(, ) __VA_ARGS__)

// SEELE_ASSERT / SEELE_ASSERT_AT for checks that only matter while debugging:
// compiled out when NDEBUG is defined (the Release build), so neither the
// location nor the condition is evaluated.
#if defined(NDEBUG)
#define SEELE_DASSERT_AT(location, condition, ...)                                                 \
    do {                                                                                           \
    } while(false)
#define SEELE_DASSERT(condition, ...)                                                              \
    do {                                                                                           \
    } while(false)
#else
#define SEELE_DASSERT_AT(location, condition, ...)                                                 \
    SEELE_ASSERT_AT(location, condition __VA_OPT__(, ) __VA_ARGS__)
#define SEELE_DASSERT(condition, ...) SEELE_ASSERT(condition __VA_OPT__(, ) __VA_ARGS__)
#endif

// Tell the compiler that `condition` always holds, without checking it. It is
// a proof, not a test: a false condition makes the program's behaviour
// undefined. Reach for SEELE_ASSERT unless the branch shows up in a profile.
#define SEELE_ASSUME(condition) [[assume(condition)]]
