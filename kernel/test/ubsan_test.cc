#ifndef SEELE_UBSAN
#error "SEELE_UBSAN is not defined: build the kernel through CMake (see CMakeLists.txt)"
#endif

#if SEELE_UBSAN

#include <cstdint>

#include "test/ktest.h"

namespace {

struct[[= ktest::suite{"ubsan"}]] UbsanSuite {
    [[ = ktest::test, = ktest::tag{"ubsan"} ]] static void runtime_checks() {
        KTEST_EXPECT_PANIC(
            {
                volatile int32_t a = INT32_MAX;
                volatile int32_t b = 1;
                volatile int32_t r = a + b;
                (void)r;
            },
            "add overflow");

        KTEST_EXPECT_PANIC(
            {
                volatile int32_t a = 1;
                volatile int32_t b = 32;
                volatile int32_t r = a << b;
                (void)r;
            },
            "shift out of bounds");

        int arr[4] = {1, 2, 3, 4};
        KTEST_EXPECT_PANIC(
            {
                volatile int idx = 4;
                volatile int r = arr[idx];
                (void)r;
            },
            "out of bounds");

        KTEST_EXPECT_PANIC(
            {
                volatile int32_t a = 10;
                volatile int32_t b = 0;
                volatile int32_t r = a / b;
                (void)r;
            },
            "divrem overflow");

        KTEST_EXPECT_PANIC(
            {
                volatile const int32_t* volatile p = nullptr;
                volatile int32_t r = *p;
                (void)r;
            },
            "null pointer");

        alignas(8) uint8_t buf[16]{};
        KTEST_EXPECT_PANIC(
            {
                volatile uintptr_t addr = reinterpret_cast<uintptr_t>(buf) + 1;
                volatile const uint64_t* volatile p = reinterpret_cast<const uint64_t*>(addr);
                volatile uint64_t r = *p;
                (void)r;
            },
            "misaligned");
    }
};

KTEST_SUITE(UbsanSuite);

}  // namespace

#endif  // SEELE_UBSAN
