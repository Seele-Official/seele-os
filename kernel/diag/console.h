#pragma once

// Synchronous kernel console output: logging, formatted printing, and panic
// emergency diagnostics.
//
// - Formatting: print()/println()/LOG_* validate literal format strings at
//   compile time via util/format.h; vprint()/vprintln() parse runtime
//   string_views with the same grammar via vformat_to().
// - Log / normal output (Path 2): serialized per call under the console
//   spinlock and transmitted synchronously in chunks via
//   console::Sink::write_sync() without scheduling (safe in early boot, normal
//   threads, traps, and non-reentrant interrupts). Dropped once panic mode is
//   latched so surviving harts do not clutter or contend with crash output.
//   `LOG_*` and `console::log()`/`vlog()` are filtered against
//   `-DSEELE_LOG_LEVEL`; `print()`/`println()` and emergency output are never
//   filtered.
// - Emergency output (Path 1): print_emergency()/println_emergency()/
//   vprint_emergency() always bypass locks and write straight to
//   console::Sink::write_emergency(), so panic() and debug::print_stacktrace()
//   cannot deadlock on console or device locks.
// - Interactive syscall I/O (Path 3) is separate and runs directly against the
//   schedulable `io::CharDevice` interface (io/char_device.h).

#include <cstddef>
#include <cstdint>
#include <source_location>
#include <string_view>

#include "diag/console_sink.h"
#include "util/enum.h"
#include "util/format.h"
#include "util/path.h"

// The unchecked layer: the caller guarantees that fmt is well formed and that
// every placeholder has a matching argument. vprint() formats through
// vformat_to() with the same grammar the compile-time check used.
void vprint(std::string_view fmt, format_args args) noexcept;
void vprintln(std::string_view fmt, format_args args) noexcept;

template <typename... Args>
void print(format_string<Args...> fmt, Args&&... args) noexcept {
    ::vprint(fmt.get(), ::make_format_args(args...));
}

template <typename... Args>
void println(format_string<Args...> fmt, Args&&... args) noexcept {
    ::vprintln(fmt.get(), ::make_format_args(args...));
}

namespace console {

// Minimum compiled-in log level (-DSEELE_LOG_LEVEL). Numeric order matches
// `Level` (0=DEBUG, 1=INFO, 2=WARN, 3=ERROR, 4=OFF).
#ifndef SEELE_LOG_LEVEL
#error "SEELE_LOG_LEVEL is not defined: build the kernel through CMake (see CMakeLists.txt)"
#endif
#if SEELE_LOG_LEVEL < 0 || SEELE_LOG_LEVEL > 4
#error "SEELE_LOG_LEVEL must be in [0 (DEBUG), 4 (OFF)]"
#endif

enum class[[= enum_format{"[UNKNOWN] "}]] Level : uint8_t {
    Debug[[= enum_label{"[DEBUG] "}]] = 0,
    Info[[= enum_label{"[INFO] "}]] = 1,
    Warn[[= enum_label{"[WARN] "}]] = 2,
    Err[[= enum_label{"[ERROR] "}]] = 3,
};

constexpr uint8_t LOG_LEVEL_DEBUG = static_cast<uint8_t>(Level::Debug);
constexpr uint8_t LOG_LEVEL_INFO = static_cast<uint8_t>(Level::Info);
constexpr uint8_t LOG_LEVEL_WARN = static_cast<uint8_t>(Level::Warn);
constexpr uint8_t LOG_LEVEL_ERR = static_cast<uint8_t>(Level::Err);
constexpr uint8_t LOG_LEVEL_OFF = LOG_LEVEL_ERR + 1;

static_assert(LOG_LEVEL_DEBUG == 0 && LOG_LEVEL_OFF == 4);

constexpr uint8_t MIN_LOG_LEVEL = static_cast<uint8_t>(SEELE_LOG_LEVEL);

[[nodiscard]] constexpr bool level_enabled(Level level,
                                           uint8_t min_level = MIN_LOG_LEVEL) noexcept {
    return static_cast<uint8_t>(level) >= min_level;
}

// Runtime log level threshold (defaults to `MIN_LOG_LEVEL`, clamped to
// `[MIN_LOG_LEVEL, LOG_LEVEL_OFF]`). Levels below `MIN_LOG_LEVEL` remain
// compiled out by `LOG_*`; raising the runtime threshold suppresses noisier
// logs (e.g. during KTest runs) without rebuilding.
void set_min_level(uint8_t level) noexcept;
[[nodiscard]] uint8_t min_level() noexcept;

// Strip leading path components ("kernel/kmain.cc" -> "kmain.cc").
[[nodiscard]] constexpr std::string_view file_basename(PathView file) noexcept {
    return file.filename();
}

// Install `sink` as the active synchronous console output backend. Called by
// the driver core when a probed object exposes `console::Sink` through
// `interface_cast`. Flushes any previous sink under the console lock before
// handing over so early-to-driver transition preserves output order.
void attach(Sink& sink) noexcept;

// Lockless boot-time output attachment for the early platform console
// (platform/early.h). Installs a polled `console::Sink` before locks,
// interrupts, or other harts exist.
void attach_boot(Sink& sink) noexcept;

// Whether an output sink (early or full driver) is attached.
[[nodiscard]] bool attached() noexcept;

// Drain all pending output on the attached console::Sink (including any
// buffered async io::CharDevice TX on a shared UART) and wait until hardware
// is quiet. Takes console + device locks (never schedules). No-op once panic is
// latched.
void flush() noexcept;

// Latch panic mode and silence the attached sink's interrupts without taking
// locks. Normal console output is dropped afterwards; panic callers print
// through the dedicated emergency functions below.
void enter_panic() noexcept;

// Lock-free emergency output for panic() and debug::print_stacktrace(). Always
// writes directly via console::Sink::write_emergency() without touching console
// or device locks.
void vprint_emergency(std::string_view fmt, format_args args) noexcept;
void vprintln_emergency(std::string_view fmt, format_args args) noexcept;

template <typename... Args>
void print_emergency(format_string<Args...> fmt, Args&&... args) noexcept {
    vprint_emergency(fmt.get(), ::make_format_args(args...));
}

template <typename... Args>
void println_emergency(format_string<Args...> fmt, Args&&... args) noexcept {
    vprintln_emergency(fmt.get(), ::make_format_args(args...));
}

void
    vlog(Level level, std::source_location source, std::string_view fmt, format_args args) noexcept;

template <typename... Args>
void log(Level level,
         std::source_location source,
         format_string<Args...> fmt,
         Args&&... args) noexcept {
    vlog(level, source, fmt.get(), ::make_format_args(args...));
}

}  // namespace console

// Filtered-out levels are discarded by `if constexpr`, avoiding runtime
// argument evaluation and `.rodata` format strings while keeping call sites
// type- and name-checked across every `SEELE_LOG_LEVEL` configuration.
#define LOG_DEBUG(...)                                                                             \
    do {                                                                                           \
        if constexpr(::console::level_enabled(::console::Level::Debug)) {                          \
            ::console::log(::console::Level::Debug, std::source_location::current(), __VA_ARGS__); \
        }                                                                                          \
    } while(false)
#define LOG_INFO(...)                                                                              \
    do {                                                                                           \
        if constexpr(::console::level_enabled(::console::Level::Info)) {                           \
            ::console::log(::console::Level::Info, std::source_location::current(), __VA_ARGS__);  \
        }                                                                                          \
    } while(false)
#define LOG_WARN(...)                                                                              \
    do {                                                                                           \
        if constexpr(::console::level_enabled(::console::Level::Warn)) {                           \
            ::console::log(::console::Level::Warn, std::source_location::current(), __VA_ARGS__);  \
        }                                                                                          \
    } while(false)
#define LOG_ERR(...)                                                                               \
    do {                                                                                           \
        if constexpr(::console::level_enabled(::console::Level::Err)) {                            \
            ::console::log(::console::Level::Err, std::source_location::current(), __VA_ARGS__);   \
        }                                                                                          \
    } while(false)
