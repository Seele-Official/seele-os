#pragma once

// Freestanding error-propagation helpers (`Result<T>`, `to_errno`, and
// `SEELE_TRY*` macros) layered directly on `std::expected<T, int64_t>`.
//
// GNU statement expressions (`__extension__({ ... })`) are strictly confined
// to this header so migrating to ISO C++ P2806 `do` expressions
// (`do { ... do_return val; }`) later only touches `SEELE_TRY` and
// `SEELE_TRY_ERRNO` with zero call-site changes.

#include <cstdint>
#include <expected>
#include <utility>

template <typename T>
using Result = std::expected<T, int64_t>;

[[nodiscard]] constexpr int64_t to_errno(Result<int64_t> res) noexcept {
    return res.has_value() ? *res : res.error();
}

[[nodiscard]] constexpr int64_t to_errno(Result<void> res) noexcept {
    return res.has_value() ? 0 : res.error();
}

// Unwrap a `Result<T>` expression, or return its error as `std::unexpected`
// from the enclosing `Result<...>`-returning function.
#define SEELE_TRY(...)                                                                             \
    __extension__({                                                                                \
        auto _seele_try_res = (__VA_ARGS__);                                                       \
        if(!_seele_try_res.has_value()) {                                                          \
            return std::unexpected(std::move(_seele_try_res.error()));                             \
        }                                                                                          \
        std::move(*_seele_try_res);                                                                \
    })

// Propagate an error from a `Result<void>` (or discarded `Result<T>`)
// expression using plain ISO C++ `do { ... } while(false)`.
#define SEELE_TRY_VOID(...)                                                                        \
    do {                                                                                           \
        auto _seele_try_res = (__VA_ARGS__);                                                       \
        if(!_seele_try_res.has_value()) {                                                          \
            return std::unexpected(std::move(_seele_try_res.error()));                             \
        }                                                                                          \
    } while(false)

// Syscall-boundary variants for `int64_t`-returning `uapi::abi::sys_*`
// handlers (which must keep scalar register return types for C ABI and
// compile-time reflection checks).
#define SEELE_TRY_ERRNO(...)                                                                       \
    __extension__({                                                                                \
        auto _seele_try_res = (__VA_ARGS__);                                                       \
        if(!_seele_try_res.has_value()) {                                                          \
            return _seele_try_res.error();                                                         \
        }                                                                                          \
        std::move(*_seele_try_res);                                                                \
    })

#define SEELE_TRY_VOID_ERRNO(...)                                                                  \
    do {                                                                                           \
        auto _seele_try_res = (__VA_ARGS__);                                                       \
        if(!_seele_try_res.has_value()) {                                                          \
            return _seele_try_res.error();                                                         \
        }                                                                                          \
    } while(false)
