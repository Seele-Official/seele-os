#include <cstdint>
#include <expected>
#include <utility>

#include "uapi/syscall.h"
#include "util/result.h"
#include <gtest/gtest.h>

namespace {

struct MoveOnly {
    int value = 0;

    constexpr explicit MoveOnly(int v) noexcept : value(v) {}

    MoveOnly(const MoveOnly&) = delete;
    MoveOnly& operator= (const MoveOnly&) = delete;

    constexpr MoveOnly(MoveOnly&& other) noexcept : value(std::exchange(other.value, -1)) {}

    constexpr MoveOnly& operator= (MoveOnly&& other) noexcept {
        if(this != &other) {
            value = std::exchange(other.value, -1);
        }
        return *this;
    }

    constexpr ~MoveOnly() noexcept = default;
};

constexpr Result<int> ok_int(int v) noexcept {
    return v;
}

constexpr Result<int> err_int(int64_t code) noexcept {
    return std::unexpected(code);
}

constexpr Result<void> ok_void() noexcept {
    return {};
}

constexpr Result<void> err_void(int64_t code) noexcept {
    return std::unexpected(code);
}

constexpr Result<int> add_via_try(Result<int> a, Result<int> b) noexcept {
    const int x = SEELE_TRY(a);
    const int y = SEELE_TRY(b);
    return x + y;
}

constexpr Result<int> nested_try(Result<int> a, Result<int> b) noexcept {
    return SEELE_TRY(add_via_try(SEELE_TRY(a), SEELE_TRY(b)));
}

static_assert(to_errno(Result<int64_t>{42}) == 42);
static_assert(to_errno(Result<int64_t>{std::unexpected(uapi::err::NOENT)}) == uapi::err::NOENT);
static_assert(to_errno(ok_void()) == 0);
static_assert(to_errno(err_void(uapi::err::INVAL)) == uapi::err::INVAL);
static_assert(*add_via_try(ok_int(10), ok_int(32)) == 42);
static_assert(add_via_try(err_int(uapi::err::BADF), ok_int(1)).error() == uapi::err::BADF);
static_assert(*nested_try(ok_int(3), ok_int(4)) == 7);
static_assert(nested_try(ok_int(3), err_int(uapi::err::IO)).error() == uapi::err::IO);

Result<MoveOnly> make_move_only(bool fail, int v) noexcept {
    if(fail) {
        return std::unexpected(uapi::err::NOMEM);
    }
    return MoveOnly{v};
}

Result<int> use_move_only(bool fail, int v) noexcept {
    MoveOnly obj = SEELE_TRY(make_move_only(fail, v));
    return obj.value * 2;
}

Result<int> try_short_circuit(bool fail_first, bool& second_called) noexcept {
    const int a = SEELE_TRY(fail_first ? err_int(uapi::err::BUSY) : ok_int(5));
    second_called = true;
    return a + 1;
}

Result<int> try_void_flow(bool fail_first, bool& after_called) noexcept {
    SEELE_TRY_VOID(fail_first ? err_void(uapi::err::ACCES) : ok_void());
    after_called = true;
    return 99;
}

int64_t syscall_style_value(bool fail, int64_t v) noexcept {
    const int64_t out = SEELE_TRY_ERRNO(fail ? Result<int64_t>{std::unexpected(uapi::err::NOENT)}
                                             : Result<int64_t>{v});
    return out + 1;
}

int64_t syscall_style_void(bool fail, bool& after_called) noexcept {
    SEELE_TRY_VOID_ERRNO(fail ? err_void(uapi::err::PERM) : ok_void());
    after_called = true;
    return 0;
}

TEST(ResultTest, ToErrnoConversion) {
    EXPECT_EQ(to_errno(Result<int64_t>{0}), 0);
    EXPECT_EQ(to_errno(Result<int64_t>{123}), 123);
    EXPECT_EQ(to_errno(Result<int64_t>{std::unexpected(uapi::err::BADF)}), uapi::err::BADF);
    EXPECT_EQ(to_errno(ok_void()), 0);
    EXPECT_EQ(to_errno(err_void(uapi::err::NOMEM)), uapi::err::NOMEM);
}

TEST(ResultTest, TryValueMoveOnlyNestedAndShortCircuit) {
    EXPECT_EQ(*use_move_only(false, 21), 42);
    EXPECT_EQ(use_move_only(true, 21).error(), uapi::err::NOMEM);

    bool second_called = false;
    auto err_res = try_short_circuit(true, second_called);
    EXPECT_FALSE(err_res.has_value());
    EXPECT_EQ(err_res.error(), uapi::err::BUSY);
    EXPECT_FALSE(second_called);

    auto ok_res = try_short_circuit(false, second_called);
    ASSERT_TRUE(ok_res.has_value());
    EXPECT_EQ(*ok_res, 6);
    EXPECT_TRUE(second_called);
}

TEST(ResultTest, TryVoidAndErrnoVariants) {
    bool after = false;
    auto v_err = try_void_flow(true, after);
    EXPECT_FALSE(v_err.has_value());
    EXPECT_EQ(v_err.error(), uapi::err::ACCES);
    EXPECT_FALSE(after);

    auto v_ok = try_void_flow(false, after);
    ASSERT_TRUE(v_ok.has_value());
    EXPECT_EQ(*v_ok, 99);
    EXPECT_TRUE(after);

    EXPECT_EQ(syscall_style_value(false, 41), 42);
    EXPECT_EQ(syscall_style_value(true, 41), uapi::err::NOENT);

    bool sys_after = false;
    EXPECT_EQ(syscall_style_void(true, sys_after), uapi::err::PERM);
    EXPECT_FALSE(sys_after);
    EXPECT_EQ(syscall_style_void(false, sys_after), 0);
    EXPECT_TRUE(sys_after);
}

TEST(ResultTest, VariadicCommasAndMultiLevelNesting) {
    auto fn = [](bool fail) noexcept -> Result<int> {
        const int a = SEELE_TRY(std::expected<int, int64_t>{42});
        const int b = SEELE_TRY(add_via_try(SEELE_TRY(fail ? err_int(uapi::err::IO) : ok_int(1)),
                                            SEELE_TRY(ok_int(a))));
        return b;
    };
    EXPECT_EQ(*fn(false), 43);
    EXPECT_EQ(fn(true).error(), uapi::err::IO);
}

}  // namespace
