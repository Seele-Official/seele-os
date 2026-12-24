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

#define SEELE_TRY_CONCAT_IMPL(a, b) a##b
#define SEELE_TRY_CONCAT(a, b) SEELE_TRY_CONCAT_IMPL(a, b)
#define SEELE_TRY_UNIQUE_VAR(prefix) SEELE_TRY_CONCAT(prefix, __COUNTER__)

#define SEELE_TRY_IMPL(res_var, ...)                                                               \
    __extension__({                                                                                \
        auto res_var = (__VA_ARGS__);                                                              \
        if(!res_var.has_value()) {                                                                 \
            return std::unexpected(std::move(res_var.error()));                                    \
        }                                                                                          \
        std::move(*res_var);                                                                       \
    })

#define SEELE_TRY_VOID_IMPL(res_var, ...)                                                          \
    do {                                                                                           \
        auto res_var = (__VA_ARGS__);                                                              \
        if(!res_var.has_value()) {                                                                 \
            return std::unexpected(std::move(res_var.error()));                                    \
        }                                                                                          \
    } while(false)

#define SEELE_TRY_ERRNO_IMPL(res_var, ...)                                                         \
    __extension__({                                                                                \
        auto res_var = (__VA_ARGS__);                                                              \
        if(!res_var.has_value()) {                                                                 \
            return res_var.error();                                                                \
        }                                                                                          \
        std::move(*res_var);                                                                       \
    })

#define SEELE_TRY_VOID_ERRNO_IMPL(res_var, ...)                                                    \
    do {                                                                                           \
        auto res_var = (__VA_ARGS__);                                                              \
        if(!res_var.has_value()) {                                                                 \
            return res_var.error();                                                                \
        }                                                                                          \
    } while(false)

// Unwrap a `Result<T>` expression, or return its error as `std::unexpected`
// from the enclosing `Result<...>`-returning function.
#define SEELE_TRY(...) SEELE_TRY_IMPL(SEELE_TRY_UNIQUE_VAR(_seele_try_res_), __VA_ARGS__)

// Propagate an error from a `Result<void>` (or discarded `Result<T>`)
// expression using plain ISO C++ `do { ... } while(false)`.
#define SEELE_TRY_VOID(...) SEELE_TRY_VOID_IMPL(SEELE_TRY_UNIQUE_VAR(_seele_try_res_), __VA_ARGS__)

// Syscall-boundary variants for `int64_t`-returning `uapi::abi::sys_*`
// handlers (which must keep scalar register return types for C ABI and
// compile-time reflection checks).
#define SEELE_TRY_ERRNO(...)                                                                       \
    SEELE_TRY_ERRNO_IMPL(SEELE_TRY_UNIQUE_VAR(_seele_try_res_), __VA_ARGS__)

#define SEELE_TRY_VOID_ERRNO(...)                                                                  \
    SEELE_TRY_VOID_ERRNO_IMPL(SEELE_TRY_UNIQUE_VAR(_seele_try_res_), __VA_ARGS__)
