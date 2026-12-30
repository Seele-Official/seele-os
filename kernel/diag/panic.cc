#include "diag/panic.h"

#include <cstddef>
#include <cstdint>
#include <source_location>
#include <span>
#include <string_view>

#include "arch/riscv.h"
#include "dev/power.h"
#include "diag/console.h"
#include "diag/stacktrace.h"

#ifndef SEELE_TESTS
#error "SEELE_TESTS is not defined: build the kernel through CMake (see CMakeLists.txt)"
#endif

#if SEELE_TESTS
#include "test/expect_panic.h"
#endif

namespace {

// No interrupt is going to make a panicked hart useful again, so stop taking
// them and wait in the lowest-power state available instead of spinning.
// Clearing the per-source enables matters for more than tidiness: wfi is
// allowed to return immediately while an enabled source is pending, so a hart
// that parked with a pending timer would loop hot instead of sleeping.
[[noreturn]] void park() noexcept {
    riscv::intr_off();
    riscv::csrw(riscv::registers::sie, 0);
#if SEELE_TESTS
    dev::poweroff_emergency(1);
#endif
    while(true) {
        riscv::wfi();
    }
}

// The first thing every panic entry does, before any output. Masking interrupts
// keeps the report on this hart: with SIE set, the next timer or external
// interrupt can preempt the panicking code into the trap path, which schedules
// other threads and leaves this hart running them -- the panic would then be
// interleaved with, or never finish, its own report. It also keeps the frame
// chain that debug::print_stacktrace() walks from being swapped out under the
// walk.
// Latch the console's polled path only afterwards, so no part of the report can
// still take a lock or depend on an interrupt.
void begin_panic() noexcept {
    riscv::intr_off();
    console::enter_panic();
}

void print_position(const char* file,
                    uint32_t line,
                    uint32_t column,
                    const char* function) noexcept {
    const bool has_file = file != nullptr && file[0] != '\0';
    const bool has_func = function != nullptr && function[0] != '\0';
    if(!has_file && line == 0 && column == 0 && !has_func) {
        return;
    }
    const std::string_view name =
        has_file ? console::file_basename(file) : std::string_view{"(unknown)"};
    if(has_func) {
        console::println_emergency("  at {}:{} in {}", name, line, function);
    } else if(column != 0) {
        console::println_emergency("  at {}:{}:{}", name, line, column);
    } else {
        console::println_emergency("  at {}:{}", name, line);
    }
}

// The single panic path behind panic(), debug::vpanic()/panicf(), and
// SEELE_ASSERT / SEELE_DASSERT. Non-null `assert_cond` prefixes the message
// with "assertion failed: <cond>"; an empty `fmt` means no message body.
[[noreturn]] void panic_impl(const char* file,
                             uint32_t line,
                             uint32_t column,
                             const char* function,
                             const char* assert_cond,
                             std::string_view fmt,
                             format_args args) noexcept {
#if SEELE_TESTS
    if(ktest::panic_trap* const trap = ktest::take_panic_trap(); trap != nullptr) {
        char buf[ktest::PANIC_MSG_CAPACITY]{};
        size_t pos = 0;
        auto append = [&](std::string_view text) noexcept {
            const size_t rem = sizeof(buf) - pos;
            const size_t n = text.size() < rem ? text.size() : rem;
            for(size_t i = 0; i < n; ++i) {
                buf[pos + i] = text[i];
            }
            pos += n;
        };
        if(assert_cond != nullptr) {
            append("assertion failed: ");
            append(assert_cond);
            if(!fmt.empty()) {
                append(": ");
            }
        }
        if(!fmt.empty()) {
            pos += vformat_to(std::span<char>{buf + pos, sizeof(buf) - pos}, fmt, args);
        }
        (void)trap->msg.assign(std::string_view{buf, pos});
        ktest::resume_panic_trap(*trap);
    }
#endif
    // From here on every line goes through the dedicated lock-free emergency
    // output path straight to hardware polling. That lets panic() report even
    // while already holding the console or UART lock.
    begin_panic();

    console::print_emergency("panic: ");
    if(assert_cond != nullptr) {
        console::print_emergency("assertion failed: {}", assert_cond);
        if(!fmt.empty()) {
            console::print_emergency(": ");
        }
    }
    if(!fmt.empty()) {
        console::vprintln_emergency(fmt, args);
    } else {
        console::println_emergency("");
    }
    print_position(file, line, column, function);
    console::println_emergency("stack trace:");
    debug::print_stacktrace();
    park();
}

}  // namespace

extern "C" [[noreturn]] void panic(const char* message) {
    const char* const text = message != nullptr ? message : "(null)";
    panic_impl(nullptr, 0, 0, nullptr, nullptr, "{}", ::make_format_args(text));
}

void debug::vpanic(const char* file,
                   uint32_t line,
                   uint32_t column,
                   const char* function,
                   std::string_view fmt,
                   format_args args) noexcept {
    panic_impl(file, line, column, function, nullptr, fmt, args);
}

void debug::vassert_fail(std::source_location location,
                         const char* condition,
                         std::string_view fmt,
                         format_args args) noexcept {
    panic_impl(location.file_name(),
               location.line(),
               location.column(),
               location.function_name(),
               condition != nullptr ? condition : "(null)",
               fmt,
               args);
}
