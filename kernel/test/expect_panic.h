#pragma once

// Panic-catching support for in-kernel KTest cases (`SEELE_TESTS == 1`).
//
// Contract for `KTEST_EXPECT_PANIC(stmt, expected_substr)`:
//   - Single-hart `KTEST_CASE` only (never use inside `KTEST_SMP_CASE`).
//   - `Spinlock::held_depth() == 0` when entering `KTEST_EXPECT_PANIC`.
//   - No objects with non-trivial destructors inside `stmt`: unwinding uses
//     `ktest_longjmp()`, so stack destructors inside `stmt` will not run.
//   - Avoid unparenthesized top-level commas inside `stmt`.

#include <cstddef>
#include <cstdint>
#include <source_location>
#include <string_view>

#include "util/fixed_string.h"

struct panic_jmp_buf {
    uint64_t regs[14];
};

static_assert(sizeof(panic_jmp_buf) == 112);

extern "C" __attribute__((returns_twice)) int ktest_setjmp(panic_jmp_buf* buf) noexcept;
extern "C" [[noreturn]] void ktest_longjmp(const panic_jmp_buf* buf, int val) noexcept;

namespace ktest {

inline constexpr std::size_t PANIC_MSG_CAPACITY = 256;

struct panic_trap {
    panic_jmp_buf jmp{};
    FixedString<PANIC_MSG_CAPACITY> msg{};
    const void* owner = nullptr;
};

// If a panic trap is armed for the calling hart and current thread, disable
// interrupts, disarm the slot, and return the trap pointer. Returns nullptr
// without changing interrupt state when no matching trap is armed.
[[nodiscard]] panic_trap* take_panic_trap() noexcept;

// Jump back to the `catch_panic()` frame owning `trap`.
[[noreturn]] void resume_panic_trap(const panic_trap& trap) noexcept;

// Execute `fn(ctx)` under a per-hart panic trap. Returns true (and populates
// `out_msg`, restoring `sstatus.SIE`) if `fn` triggered a panic, or false if
// `fn` returned normally.
[[nodiscard]] bool catch_panic(void (*fn)(void*) noexcept,
                               void* ctx,
                               FixedString<PANIC_MSG_CAPACITY>& out_msg) noexcept;

void expect_panic_impl(void (*fn)(void*) noexcept,
                       void* ctx,
                       std::string_view expected_substr,
                       const char* expr_text,
                       std::source_location location) noexcept;

}  // namespace ktest

#define KTEST_EXPECT_PANIC(stmt, expected_substr)                                                  \
    do {                                                                                           \
        auto _ktest_panic_fn = [&]() noexcept {                                                    \
            stmt;                                                                                  \
        };                                                                                         \
        ::ktest::expect_panic_impl(                                                                \
            [](void* _ctx) noexcept { (*static_cast<decltype(_ktest_panic_fn)*>(_ctx))(); },       \
            &_ktest_panic_fn,                                                                      \
            (expected_substr),                                                                     \
            #stmt,                                                                                 \
            std::source_location::current());                                                      \
    } while(false)
