#pragma once

// The kernel's last-resort stop, and the debug checks built on it.
//
// panic() prints the message and the call stack that led to it, then parks the
// calling hart. It never returns, and there is nothing to unwind: no caller can
// recover from a panic, so the only job left is to make the failure readable.
//
// The stack trace is best effort. It walks the frame-pointer chain, so frames
// from code built without -fno-omit-frame-pointer (assembly stubs) simply end
// the walk; that is why the output is diagnostics, not a contract.
//
// Implemented in panic.cc, next to the C++ entry points the macros below use.
// The C++ side is namespace debug: a kernel check needs a source position, a
// formatted message and the stack trace, while the C ABI only gets a string.
// Assertion macros (`SEELE_ASSERT*`, `SEELE_DASSERT*`, `SEELE_ASSUME`) live in
// `util/assert.h` and route to `debug::vassert_fail()` in panic.cc.

#include <cstdint>
#include <source_location>
#include <string_view>

#include "util/assert.h"
#include "util/format.h"

// The C ABI entry point. C++ callers should use debug::panicf(), which also
// records where the panic came from.
extern "C" [[noreturn]] void panic(const char* message);

namespace debug {

// Print "panic: <message>", the source position when present, and the stack
// trace, then park the hart. The message is formatted like println(): the
// literal is checked at the call site and the arguments follow the same
// grammar.
[[noreturn]] void vpanic(const char* file,
                         uint32_t line,
                         uint32_t column,
                         const char* function,
                         std::string_view fmt,
                         format_args args) noexcept;

[[noreturn]] inline void vpanic(std::source_location location,
                                std::string_view fmt,
                                format_args args) noexcept {
    vpanic(location.file_name(),
           location.line(),
           location.column(),
           location.function_name(),
           fmt,
           args);
}

template <typename... Args>
[[noreturn]] void panicf(std::source_location location,
                         format_string<Args...> fmt,
                         Args&&... args) noexcept {
    vpanic(location, fmt.get(), ::make_format_args(args...));
}

}  // namespace debug

// Stop with a formatted message, the source position and the stack trace.
#define SEELE_PANIC(...) ::debug::panicf(std::source_location::current(), __VA_ARGS__)

// Mark a point the code must never reach. Unlike std::unreachable() (which is
// undefined behavior or lowers to a bare trap instruction), this panics
// directly with the call site's source location and stack trace.
#define SEELE_UNREACHABLE()                                                                        \
    ::debug::panicf(std::source_location::current(), "unreachable code reached")
