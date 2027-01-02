#pragma once

// Freestanding C++26 in-kernel test framework (`SEELE_TESTS == 1`).
//
// Test suites are defined as ordinary C++ structs annotated with
// `[[= ktest::suite{"..."}]]`, `[[= ktest::test]]`, `[[= ktest::smp]]`,
// `[[= ktest::min_harts{N}]]`, `[[= ktest::tag{"..."}]]`,
// `[[= ktest::timeout_ms{N}]]`, `[[= ktest::allow_leak{...}]]`, and
// `[[= ktest::disabled{"..."}]]`, then registered with `KTEST_SUITE(Suite)`
// into `.ktest_suites` inside `.rodata` (zero heap allocation, no
// `.init_array` constructors).
//
// Non-static test methods automatically construct `Suite inst{}` on the stack,
// call optional `set_up()` / `tear_down()`, and (for `[[= ktest::smp]]`
// methods) share `&inst` across all participating harts while `set_up()` and
// `tear_down()` run single-threaded on hart 0.
//
// All `KTEST_ASSERT*` macros poison the active `Context` via `abort_case()` so
// sibling harts waiting in `KTEST_BARRIER()` unblock immediately without
// deadlocking.

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <source_location>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "diag/console.h"
#include "ktest/annotations.h"
#include "ktest/filter.h"
#include "ktest/suite.h"
#include "ktest/value_format.h"
#include "test/expect_panic.h"
#include "uapi/err_name.h"
#include "util/fixed_string.h"
#include "util/format.h"

namespace ktest {

inline constexpr size_t TRACE_STACK_DEPTH = 8;
inline constexpr size_t TRACE_MSG_CAPACITY = 128;
inline constexpr size_t SKIP_REASON_CAPACITY = 128;

// Per-case execution state shared in `.bss` across all participating harts.
class Context {
public:
    constexpr Context() noexcept = default;

    explicit constexpr Context(size_t hart_count,
                               uint64_t deadline_ticks = 0,
                               bool is_smp = false) noexcept :
        m_hart_count(hart_count), m_deadline_ticks(deadline_ticks), m_is_smp(is_smp) {}

    Context(const Context&) = delete;
    Context& operator= (const Context&) = delete;

    void reset(size_t hart_count, uint64_t deadline_ticks = 0, bool is_smp = false) noexcept {
        m_hart_count = hart_count;
        m_deadline_ticks = deadline_ticks;
        m_is_smp = is_smp;
        m_failures.store(0, std::memory_order_relaxed);
        m_aborted.store(false, std::memory_order_relaxed);
        m_skip_claimed.store(false, std::memory_order_relaxed);
        m_skipped.store(false, std::memory_order_relaxed);
        m_skip_reason.clear();
        m_barrier_arrived.store(0, std::memory_order_relaxed);
        m_barrier_generation.store(0, std::memory_order_release);
    }

    // Number of harts participating in this test (`1` for single-hart cases,
    // online hart count for SMP cases).
    [[nodiscard]] size_t hart_count() const noexcept {
        return m_hart_count;
    }

    [[nodiscard]] bool is_smp() const noexcept {
        return m_is_smp;
    }

    [[nodiscard]] uint32_t failure_count() const noexcept {
        return m_failures.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool failed() const noexcept {
        return m_failures.load(std::memory_order_acquire) != 0;
    }

    [[nodiscard]] bool aborted() const noexcept {
        return m_aborted.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool skipped() const noexcept {
        return m_skipped.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::string_view skip_reason() const noexcept {
        return m_skip_reason.view();
    }

    // Poison the active case so any sibling harts spinning in `barrier()`
    // unblock immediately and unwind without deadlocking.
    void abort_case() noexcept {
        m_aborted.store(true, std::memory_order_release);
    }

    void skip(std::string_view reason = {}) noexcept;
    void skip_formatted(std::string_view fmt, format_args args) noexcept;

    // Reusable sense-reversing spin barrier across `hart_count()` participants.
    // Returns `true` when all harts arrived cleanly, or `false` if the case was
    // aborted or exceeded `m_deadline_ticks`.
    [[nodiscard]] bool barrier() noexcept;

    void fail(const char* expr, std::source_location location) noexcept;

    void fail_with_note(const char* expr,
                        std::source_location location,
                        std::string_view note_fmt,
                        format_args note_args) noexcept;

    void fail_message(std::string_view message, std::source_location location) noexcept;

    void fail_message_formatted(std::source_location location,
                                std::string_view fmt,
                                format_args args) noexcept;

    void fail_vformatted(std::source_location location,
                         std::string_view fmt,
                         format_args args) noexcept;

    void fail_vformatted_with_note(std::source_location location,
                                   std::string_view note_fmt,
                                   format_args note_args,
                                   std::string_view fmt,
                                   format_args args) noexcept;

    void fail_binary(const char* op,
                     const char* lhs_expr,
                     const char* rhs_expr,
                     format_args values,
                     std::source_location location) noexcept;

    void fail_binary_with_note(const char* op,
                               const char* lhs_expr,
                               const char* rhs_expr,
                               format_args values,
                               std::source_location location,
                               std::string_view note_fmt,
                               format_args note_args) noexcept;

    template <typename... Args>
    void fail_formatted(std::source_location location,
                        format_string<Args...> fmt,
                        Args&&... args) noexcept {
        fail_vformatted(location, fmt.get(), ::make_format_args(args...));
    }

    template <typename... Args>
    void fail_formatted_with_note(std::source_location location,
                                  std::string_view note_fmt,
                                  format_args note_args,
                                  format_string<Args...> fmt,
                                  Args&&... args) noexcept {
        fail_vformatted_with_note(location,
                                  note_fmt,
                                  note_args,
                                  fmt.get(),
                                  ::make_format_args(args...));
    }

private:
    size_t m_hart_count = 1;
    uint64_t m_deadline_ticks = 0;
    bool m_is_smp = false;
    std::atomic<uint32_t> m_failures{0};
    std::atomic<bool> m_aborted{false};
    std::atomic<bool> m_skip_claimed{false};
    std::atomic<bool> m_skipped{false};
    FixedString<SKIP_REASON_CAPACITY> m_skip_reason{};
    std::atomic<size_t> m_barrier_arrived{0};
    std::atomic<uint32_t> m_barrier_generation{0};
};

// Active test context for the currently running case.
[[nodiscard]] Context& current() noexcept;

// Convenience wrappers around `current()` for test bodies.
[[nodiscard]] inline size_t hart_count() noexcept {
    return current().hart_count();
}

inline bool barrier() noexcept {
    return current().barrier();
}

namespace detail {

[[nodiscard]] bool push_trace_formatted(std::string_view fmt, format_args args) noexcept;
void pop_trace() noexcept;

class BufferSink final : public FormatSink {
public:
    constexpr explicit BufferSink(std::span<char> buf) noexcept : m_buf(buf) {}

    constexpr void write(std::string_view text) noexcept override {
        const size_t rem = m_buf.size() - m_len;
        const size_t n = text.size() < rem ? text.size() : rem;
        for(size_t i = 0; i < n; ++i) {
            m_buf[m_len + i] = text[i];
        }
        m_len += n;
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return std::string_view{m_buf.data(), m_len};
    }

private:
    std::span<char> m_buf;
    size_t m_len = 0;
};

enum class CmpOp : uint8_t {
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
};

template <CmpOp Op, typename L, typename R>
[[nodiscard]] constexpr bool eval_cmp(const L& lhs, const R& rhs) noexcept {
    if constexpr(Op == CmpOp::Eq) {
        return cmp_eq(lhs, rhs);
    } else if constexpr(Op == CmpOp::Ne) {
        return cmp_ne(lhs, rhs);
    } else if constexpr(Op == CmpOp::Lt) {
        return cmp_lt(lhs, rhs);
    } else if constexpr(Op == CmpOp::Le) {
        return cmp_le(lhs, rhs);
    } else if constexpr(Op == CmpOp::Gt) {
        return cmp_gt(lhs, rhs);
    } else {
        return cmp_ge(lhs, rhs);
    }
}

template <CmpOp Op>
[[nodiscard]] constexpr const char* cmp_op_str() noexcept {
    if constexpr(Op == CmpOp::Eq) {
        return "==";
    } else if constexpr(Op == CmpOp::Ne) {
        return "!=";
    } else if constexpr(Op == CmpOp::Lt) {
        return "<";
    } else if constexpr(Op == CmpOp::Le) {
        return "<=";
    } else if constexpr(Op == CmpOp::Gt) {
        return ">";
    } else {
        return ">=";
    }
}

[[nodiscard]] inline bool
    check_cond(Context& ctx, bool cond, const char* expr, std::source_location location) noexcept {
    if(cond) {
        return true;
    }
    ctx.fail(expr, location);
    return false;
}

template <typename... Args>
[[nodiscard]] inline bool check_cond(Context& ctx,
                                     bool cond,
                                     const char* expr,
                                     std::source_location location,
                                     format_string<Args...> fmt,
                                     Args&&... args) noexcept {
    if(cond) {
        return true;
    }
    ctx.fail_with_note(expr, location, fmt.get(), ::make_format_args(args...));
    return false;
}

template <CmpOp Op, typename L, typename R>
[[nodiscard]] bool check_cmp(Context& ctx,
                             const L& lhs,
                             const R& rhs,
                             const char* lhs_expr,
                             const char* rhs_expr,
                             std::source_location location) noexcept {
    if(eval_cmp<Op>(lhs, rhs)) {
        return true;
    }
    const ValueFormat lhs_fmt{lhs};
    const ValueFormat rhs_fmt{rhs};
    ctx.fail_binary(cmp_op_str<Op>(),
                    lhs_expr,
                    rhs_expr,
                    ::make_format_args(lhs_fmt, rhs_fmt),
                    location);
    return false;
}

template <CmpOp Op, typename L, typename R, typename... Args>
[[nodiscard]] bool check_cmp(Context& ctx,
                             const L& lhs,
                             const R& rhs,
                             const char* lhs_expr,
                             const char* rhs_expr,
                             std::source_location location,
                             format_string<Args...> fmt,
                             Args&&... args) noexcept {
    if(eval_cmp<Op>(lhs, rhs)) {
        return true;
    }
    const ValueFormat lhs_fmt{lhs};
    const ValueFormat rhs_fmt{rhs};
    ctx.fail_binary_with_note(cmp_op_str<Op>(),
                              lhs_expr,
                              rhs_expr,
                              ::make_format_args(lhs_fmt, rhs_fmt),
                              location,
                              fmt.get(),
                              ::make_format_args(args...));
    return false;
}

template <typename T>
concept has_value_result = format_value_detail::is_expected_v<std::remove_cvref_t<T>> ||
                           format_value_detail::is_optional_v<std::remove_cvref_t<T>>;

template <typename T>
concept expected_result = format_value_detail::is_expected_v<std::remove_cvref_t<T>>;

template <has_value_result R>
[[nodiscard]] bool
    check_ok(Context& ctx, const R& res, const char* expr, std::source_location location) noexcept {
    if(res.has_value()) {
        return true;
    }
    const ValueFormat res_fmt{res};
    ctx.fail_formatted(location, "expected {} to succeed, got {}", expr, res_fmt);
    return false;
}

template <has_value_result R, typename... Args>
[[nodiscard]] bool check_ok(Context& ctx,
                            const R& res,
                            const char* expr,
                            std::source_location location,
                            format_string<Args...> fmt,
                            Args&&... args) noexcept {
    if(res.has_value()) {
        return true;
    }
    const ValueFormat res_fmt{res};
    ctx.fail_formatted_with_note(location,
                                 fmt.get(),
                                 ::make_format_args(args...),
                                 "expected {} to succeed, got {}",
                                 expr,
                                 res_fmt);
    return false;
}

template <expected_result R, typename E>
[[nodiscard]] bool check_err(Context& ctx,
                             const R& res,
                             const E& expected_err,
                             const char* expr,
                             const char* err_expr,
                             std::source_location location) noexcept {
    if(!res.has_value() && cmp_eq(res.error(), expected_err)) {
        return true;
    }
    const ValueFormat res_fmt{res};
    if constexpr(std::same_as<std::remove_cvref_t<E>, int64_t>) {
        if(const auto name = uapi::err_name(expected_err); name.has_value()) {
            ctx.fail_formatted(location,
                               "expected {} to fail with {} ({} ({})), got {}",
                               expr,
                               err_expr,
                               *name,
                               expected_err,
                               res_fmt);
            return false;
        }
    }
    const ValueFormat exp_fmt{expected_err};
    ctx.fail_formatted(location,
                       "expected {} to fail with {} ({}), got {}",
                       expr,
                       err_expr,
                       exp_fmt,
                       res_fmt);
    return false;
}

template <expected_result R, typename E, typename... Args>
[[nodiscard]] bool check_err(Context& ctx,
                             const R& res,
                             const E& expected_err,
                             const char* expr,
                             const char* err_expr,
                             std::source_location location,
                             format_string<Args...> fmt,
                             Args&&... args) noexcept {
    if(!res.has_value() && cmp_eq(res.error(), expected_err)) {
        return true;
    }
    const ValueFormat res_fmt{res};
    const auto note_args = ::make_format_args(args...);
    if constexpr(std::same_as<std::remove_cvref_t<E>, int64_t>) {
        if(const auto name = uapi::err_name(expected_err); name.has_value()) {
            ctx.fail_formatted_with_note(location,
                                         fmt.get(),
                                         note_args,
                                         "expected {} to fail with {} ({} ({})), got {}",
                                         expr,
                                         err_expr,
                                         *name,
                                         expected_err,
                                         res_fmt);
            return false;
        }
    }
    const ValueFormat exp_fmt{expected_err};
    ctx.fail_formatted_with_note(location,
                                 fmt.get(),
                                 note_args,
                                 "expected {} to fail with {} ({}), got {}",
                                 expr,
                                 err_expr,
                                 exp_fmt,
                                 res_fmt);
    return false;
}

template <typename T>
[[nodiscard]] constexpr std::span<const std::byte> to_byte_span(const T& data) noexcept {
    if constexpr(std::same_as<std::remove_cvref_t<T>, std::span<const std::byte>>) {
        return data;
    } else {
        return std::as_bytes(std::span{data});
    }
}

[[nodiscard]] inline bool check_bytes_eq(Context& ctx,
                                         std::span<const std::byte> lhs,
                                         std::span<const std::byte> rhs,
                                         const char* lhs_expr,
                                         const char* rhs_expr,
                                         std::source_location location) noexcept {
    char diff_buf[192]{};
    BufferSink sink{diff_buf};
    if(format_bytes_diff(lhs, rhs, sink)) {
        return true;
    }
    ctx.fail_formatted(location, "bytes {} != {}: {}", lhs_expr, rhs_expr, sink.view());
    return false;
}

template <typename... Args>
[[nodiscard]] inline bool check_bytes_eq(Context& ctx,
                                         std::span<const std::byte> lhs,
                                         std::span<const std::byte> rhs,
                                         const char* lhs_expr,
                                         const char* rhs_expr,
                                         std::source_location location,
                                         format_string<Args...> fmt,
                                         Args&&... args) noexcept {
    char diff_buf[192]{};
    BufferSink sink{diff_buf};
    if(format_bytes_diff(lhs, rhs, sink)) {
        return true;
    }
    ctx.fail_formatted_with_note(location,
                                 fmt.get(),
                                 ::make_format_args(args...),
                                 "bytes {} != {}: {}",
                                 lhs_expr,
                                 rhs_expr,
                                 sink.view());
    return false;
}

inline void skip_case(Context& ctx) noexcept {
    ctx.skip();
}

template <typename... Args>
inline void skip_case(Context& ctx, format_string<Args...> fmt, Args&&... args) noexcept {
    ctx.skip_formatted(fmt.get(), ::make_format_args(args...));
}

inline void fail_case(Context& ctx, std::source_location location) noexcept {
    ctx.fail_message("explicit failure", location);
}

template <typename... Args>
inline void fail_case(Context& ctx,
                      std::source_location location,
                      format_string<Args...> fmt,
                      Args&&... args) noexcept {
    ctx.fail_message_formatted(location, fmt.get(), ::make_format_args(args...));
}

}  // namespace detail

// Per-hart RAII diagnostic context attached to any failures raised while in
// scope (up to `TRACE_STACK_DEPTH` nested frames per hart).
class ScopedTrace {
public:
    template <typename... Args>
    explicit ScopedTrace(format_string<Args...> fmt, Args&&... args) noexcept :
        m_pushed(detail::push_trace_formatted(fmt.get(), ::make_format_args(args...))) {}

    ~ScopedTrace() noexcept {
        if(m_pushed) {
            detail::pop_trace();
        }
    }

    ScopedTrace(const ScopedTrace&) = delete;
    ScopedTrace& operator= (const ScopedTrace&) = delete;

private:
    bool m_pushed = false;
};

// Boot-hart test runner thread entry. Executes matching cases, prints the
// summary, and powers off the machine with exit status 0 (pass) or 1 (fail).
[[noreturn]] void runner_entry();

// Secondary-hart worker thread entry. Parks while single-hart tests run and
// joins SMP cases on demand.
[[noreturn]] void worker_entry();

}  // namespace ktest

#define KTEST_DETAIL_CAT_IMPL(a, b) a##b
#define KTEST_DETAIL_CAT(a, b) KTEST_DETAIL_CAT_IMPL(a, b)

// Register a reflected KTest v2 suite struct into `.ktest_suites`.
#define KTEST_SUITE(SuiteType)                                                                     \
    static constinit const ::ktest::suite_desc ktest_suite_desc_##SuiteType                        \
        __attribute__((used, section(".ktest_suites"))) = ::ktest::make_suite_desc<SuiteType>()

// Abort-safe SMP barrier: returns from the test function immediately if any
// participating hart aborted or timed out.
#define KTEST_BARRIER()                                                                            \
    do {                                                                                           \
        if(!::ktest::barrier()) {                                                                  \
            return;                                                                                \
        }                                                                                          \
    } while(false)

#define KTEST_SCOPED_TRACE(...)                                                                    \
    const ::ktest::ScopedTrace KTEST_DETAIL_CAT(_ktest_trace_, __LINE__) {                         \
        __VA_ARGS__                                                                                \
    }

#define KTEST_EXPECT_CTX(ctx, cond, ...)                                                           \
    do {                                                                                           \
        (void)::ktest::detail::check_cond((ctx),                                                   \
                                          static_cast<bool>(cond),                                 \
                                          #cond,                                                   \
                                          std::source_location::current()                          \
                                              __VA_OPT__(, __VA_ARGS__));                          \
    } while(false)

#define KTEST_ASSERT_CTX(ctx, cond, ...)                                                           \
    do {                                                                                           \
        if(!::ktest::detail::check_cond((ctx),                                                     \
                                        static_cast<bool>(cond),                                   \
                                        #cond,                                                     \
                                        std::source_location::current()                            \
                                            __VA_OPT__(, __VA_ARGS__))) {                          \
            (ctx).abort_case();                                                                    \
            return;                                                                                \
        }                                                                                          \
    } while(false)

#define KTEST_DETAIL_EXPECT_CMP(ctx, op, lhs, rhs, ...)                                            \
    do {                                                                                           \
        (void)::ktest::detail::check_cmp<::ktest::detail::CmpOp::op>(                              \
            (ctx),                                                                                 \
            (lhs),                                                                                 \
            (rhs),                                                                                 \
            #lhs,                                                                                  \
            #rhs,                                                                                  \
            std::source_location::current() __VA_OPT__(, __VA_ARGS__));                            \
    } while(false)

#define KTEST_DETAIL_ASSERT_CMP(ctx, op, lhs, rhs, ...)                                            \
    do {                                                                                           \
        if(!::ktest::detail::check_cmp<::ktest::detail::CmpOp::op>(                                \
               (ctx),                                                                              \
               (lhs),                                                                              \
               (rhs),                                                                              \
               #lhs,                                                                               \
               #rhs,                                                                               \
               std::source_location::current() __VA_OPT__(, __VA_ARGS__))) {                       \
            (ctx).abort_case();                                                                    \
            return;                                                                                \
        }                                                                                          \
    } while(false)

#define KTEST_EXPECT_EQ_CTX(ctx, lhs, rhs, ...)                                                    \
    KTEST_DETAIL_EXPECT_CMP(ctx, Eq, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT_EQ_CTX(ctx, lhs, rhs, ...)                                                    \
    KTEST_DETAIL_ASSERT_CMP(ctx, Eq, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_EXPECT_NE_CTX(ctx, lhs, rhs, ...)                                                    \
    KTEST_DETAIL_EXPECT_CMP(ctx, Ne, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT_NE_CTX(ctx, lhs, rhs, ...)                                                    \
    KTEST_DETAIL_ASSERT_CMP(ctx, Ne, lhs, rhs __VA_OPT__(, __VA_ARGS__))

#define KTEST_EXPECT(cond, ...) KTEST_EXPECT_CTX(::ktest::current(), cond __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT(cond, ...) KTEST_ASSERT_CTX(::ktest::current(), cond __VA_OPT__(, __VA_ARGS__))

#define KTEST_EXPECT_EQ(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_EXPECT_CMP(::ktest::current(), Eq, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT_EQ(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_ASSERT_CMP(::ktest::current(), Eq, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_EXPECT_NE(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_EXPECT_CMP(::ktest::current(), Ne, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT_NE(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_ASSERT_CMP(::ktest::current(), Ne, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_EXPECT_LT(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_EXPECT_CMP(::ktest::current(), Lt, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT_LT(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_ASSERT_CMP(::ktest::current(), Lt, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_EXPECT_LE(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_EXPECT_CMP(::ktest::current(), Le, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT_LE(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_ASSERT_CMP(::ktest::current(), Le, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_EXPECT_GT(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_EXPECT_CMP(::ktest::current(), Gt, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT_GT(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_ASSERT_CMP(::ktest::current(), Gt, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_EXPECT_GE(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_EXPECT_CMP(::ktest::current(), Ge, lhs, rhs __VA_OPT__(, __VA_ARGS__))
#define KTEST_ASSERT_GE(lhs, rhs, ...)                                                             \
    KTEST_DETAIL_ASSERT_CMP(::ktest::current(), Ge, lhs, rhs __VA_OPT__(, __VA_ARGS__))

#define KTEST_EXPECT_OK(expr, ...)                                                                 \
    do {                                                                                           \
        (void)::ktest::detail::check_ok(::ktest::current(),                                        \
                                        (expr),                                                    \
                                        #expr,                                                     \
                                        std::source_location::current()                            \
                                            __VA_OPT__(, __VA_ARGS__));                            \
    } while(false)

#define KTEST_ASSERT_OK(expr, ...)                                                                 \
    do {                                                                                           \
        if(!::ktest::detail::check_ok(::ktest::current(),                                          \
                                      (expr),                                                      \
                                      #expr,                                                       \
                                      std::source_location::current()                              \
                                          __VA_OPT__(, __VA_ARGS__))) {                            \
            ::ktest::current().abort_case();                                                       \
            return;                                                                                \
        }                                                                                          \
    } while(false)

// Unwrap a `Result<T>` / `std::optional<T>` into `decl`, aborting the case on
// error/nullopt. Introduces a variable declaration, so callers must wrap it in
// `{ ... }` inside unbraced control flow.
#define KTEST_ASSERT_OK_INTO(decl, expr, ...)                                                      \
    auto KTEST_DETAIL_CAT(_ktest_ok_res_, __LINE__) = (expr);                                      \
    if(!::ktest::detail::check_ok(::ktest::current(),                                              \
                                  KTEST_DETAIL_CAT(_ktest_ok_res_, __LINE__),                      \
                                  #expr,                                                           \
                                  std::source_location::current() __VA_OPT__(, __VA_ARGS__))) {    \
        ::ktest::current().abort_case();                                                           \
        return;                                                                                    \
    }                                                                                              \
    decl = std::move(*KTEST_DETAIL_CAT(_ktest_ok_res_, __LINE__))

#define KTEST_EXPECT_ERR(expr, expected_err, ...)                                                  \
    do {                                                                                           \
        (void)::ktest::detail::check_err(::ktest::current(),                                       \
                                         (expr),                                                   \
                                         (expected_err),                                           \
                                         #expr,                                                    \
                                         #expected_err,                                            \
                                         std::source_location::current()                           \
                                             __VA_OPT__(, __VA_ARGS__));                           \
    } while(false)

#define KTEST_ASSERT_ERR(expr, expected_err, ...)                                                  \
    do {                                                                                           \
        if(!::ktest::detail::check_err(::ktest::current(),                                         \
                                       (expr),                                                     \
                                       (expected_err),                                             \
                                       #expr,                                                      \
                                       #expected_err,                                              \
                                       std::source_location::current()                             \
                                           __VA_OPT__(, __VA_ARGS__))) {                           \
            ::ktest::current().abort_case();                                                       \
            return;                                                                                \
        }                                                                                          \
    } while(false)

#define KTEST_EXPECT_BYTES_EQ(lhs_span, rhs_span, ...)                                             \
    do {                                                                                           \
        (void)::ktest::detail::check_bytes_eq(::ktest::current(),                                  \
                                              ::ktest::detail::to_byte_span(lhs_span),             \
                                              ::ktest::detail::to_byte_span(rhs_span),             \
                                              #lhs_span,                                           \
                                              #rhs_span,                                           \
                                              std::source_location::current()                      \
                                                  __VA_OPT__(, __VA_ARGS__));                      \
    } while(false)

#define KTEST_ASSERT_BYTES_EQ(lhs_span, rhs_span, ...)                                             \
    do {                                                                                           \
        if(!::ktest::detail::check_bytes_eq(::ktest::current(),                                    \
                                            ::ktest::detail::to_byte_span(lhs_span),               \
                                            ::ktest::detail::to_byte_span(rhs_span),               \
                                            #lhs_span,                                             \
                                            #rhs_span,                                             \
                                            std::source_location::current()                        \
                                                __VA_OPT__(, __VA_ARGS__))) {                      \
            ::ktest::current().abort_case();                                                       \
            return;                                                                                \
        }                                                                                          \
    } while(false)

#define KTEST_SKIP(...)                                                                            \
    do {                                                                                           \
        ::ktest::detail::skip_case(::ktest::current() __VA_OPT__(, __VA_ARGS__));                  \
        return;                                                                                    \
    } while(false)

#define KTEST_FAIL(...)                                                                            \
    do {                                                                                           \
        ::ktest::detail::fail_case(::ktest::current(),                                             \
                                   std::source_location::current() __VA_OPT__(, __VA_ARGS__));     \
    } while(false)

#define KTEST_ASSERT_NO_FAIL(stmt)                                                                 \
    do {                                                                                           \
        const uint32_t KTEST_DETAIL_CAT(_ktest_fail_before_, __LINE__) =                           \
            ::ktest::current().failure_count();                                                    \
        stmt;                                                                                      \
        if(::ktest::current().failure_count() !=                                                   \
               KTEST_DETAIL_CAT(_ktest_fail_before_, __LINE__) ||                                  \
           ::ktest::current().aborted()) {                                                         \
            ::ktest::current().abort_case();                                                       \
            return;                                                                                \
        }                                                                                          \
    } while(false)
