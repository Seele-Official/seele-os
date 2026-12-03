#include <cstddef>
#include <cstdint>
#include <tuple>
#include <type_traits>

#define SEELE_KERNEL 1
#include "uapi/syscall_table.h"
#include <gtest/gtest.h>

namespace {

enum class SampleEnum : uint32_t {
    Zero = 0,
    One = 1,
};

struct SmallAggregate {
    uint32_t a;
    uint32_t b;
};

[[maybe_unused]] int64_t valid_six_args(uint64_t,
                                        int64_t,
                                        uint16_t,
                                        SampleEnum,
                                        uapi::UserPtr<void>,
                                        const char*) noexcept {
    return 0;
}

[[maybe_unused]] void valid_void_zero() noexcept {}

// Valid signatures accepted by `uapi::detail::syscall_traits`.
static_assert(uapi::detail::syscall_traits<decltype(&valid_six_args)>::valid);
static_assert(uapi::detail::syscall_traits<decltype(&valid_six_args)>::arity == 6);
static_assert(uapi::detail::syscall_traits<decltype(&valid_void_zero)>::valid);
static_assert(uapi::detail::syscall_traits<decltype(&valid_void_zero)>::arity == 0);

// Invalid ABI signatures rejected at compile time.
static_assert(!uapi::detail::syscall_traits<int64_t (*)(uint64_t)>::valid);
static_assert(!uapi::detail::syscall_traits<int64_t (*)(uint64_t,
                                                        uint64_t,
                                                        uint64_t,
                                                        uint64_t,
                                                        uint64_t,
                                                        uint64_t,
                                                        uint64_t) noexcept>::valid);
static_assert(!uapi::detail::syscall_traits<int64_t (*)(double) noexcept>::valid);
static_assert(!uapi::detail::syscall_traits<double (*)() noexcept>::valid);
static_assert(!uapi::detail::syscall_traits<int64_t (*)(bool) noexcept>::valid);
static_assert(!uapi::detail::syscall_traits<bool (*)() noexcept>::valid);
static_assert(!uapi::detail::syscall_traits<int64_t (*)(SmallAggregate) noexcept>::valid);
static_assert(!uapi::detail::syscall_traits<SmallAggregate (*)() noexcept>::valid);

// `uapi::UserPtr<T>` must stay opaque (non-dereferenceable, no implicit pointer
// conversion) so kernel code cannot dereference user addresses directly.
template <typename T>
concept dereferenceable = requires(T value) { *value; };

static_assert(!dereferenceable<uapi::UserPtr<int>>);
static_assert(!dereferenceable<uapi::UserPtr<uapi::wait_status>>);
static_assert(!std::is_convertible_v<uapi::UserPtr<int>, int*>);
static_assert(!std::is_convertible_v<uintptr_t, uapi::UserPtr<int>>);

// Uniqueness checker catches both duplicate numbers and duplicate functions.
constexpr auto dup_number_table = std::tuple{
    uapi::syscall_entry<1, &valid_six_args>{},
    uapi::syscall_entry<1, &valid_void_zero>{},
};
static_assert(!uapi::detail::has_unique_entries(dup_number_table));

constexpr auto dup_fn_table = std::tuple{
    uapi::syscall_entry<1, &valid_void_zero>{},
    uapi::syscall_entry<2, &valid_void_zero>{},
};
static_assert(!uapi::detail::has_unique_entries(dup_fn_table));

constexpr auto unique_table = std::tuple{
    uapi::syscall_entry<1, &valid_six_args>{},
    uapi::syscall_entry<2, &valid_void_zero>{},
};
static_assert(uapi::detail::has_unique_entries(unique_table));

TEST(SyscallTableTest, UserPtrSemantics) {
    constexpr uapi::UserPtr<uapi::wait_status> null_ptr{};
    EXPECT_TRUE(null_ptr.is_null());
    EXPECT_FALSE(static_cast<bool>(null_ptr));
    EXPECT_EQ(null_ptr.raw(), uintptr_t{0});

    constexpr uapi::UserPtr<uapi::wait_status> valid_ptr{0x4000'1000};
    EXPECT_FALSE(valid_ptr.is_null());
    EXPECT_TRUE(static_cast<bool>(valid_ptr));
    EXPECT_EQ(valid_ptr.raw(), uintptr_t{0x4000'1000});
}

TEST(SyscallTableTest, TableMetadataMatchesDeclarations) {
    EXPECT_EQ(std::tuple_size_v<decltype(uapi::SYSCALL_TABLE)>, size_t{15});

    size_t noreturn_count = 0;
    size_t total_count = 0;
    std::apply(
        [&](auto... entries) {
            (([&](auto entry) {
                 ++total_count;
                 EXPECT_LE(decltype(entry)::ARITY, size_t{6});
                 if(decltype(entry)::IS_NORETURN) {
                     ++noreturn_count;
                 }
             }(entries)),
             ...);
        },
        uapi::SYSCALL_TABLE);

    EXPECT_EQ(total_count, size_t{15});
    EXPECT_EQ(noreturn_count, size_t{2});
}

}  // namespace
