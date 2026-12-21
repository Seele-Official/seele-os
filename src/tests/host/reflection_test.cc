#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

#include "diag/console.h"
#include "mm/addr.h"
#include "proc/elf_format.h"
#include "uapi/syscall.h"
#include "uapi/syscall_table.h"
#include "util/enum.h"
#include <gtest/gtest.h>

namespace {

enum class PlainColor : uint8_t {
    Red = 0,
    Green = 5,
    Blue = 9,
};

enum class SignedCode : int8_t {
    Neg[[= enum_label{"negative"}]] = -2,
    Zero = 0,
    Pos[[= enum_label{"positive"}]] = 7,
};

// Compile-time verification of generic enum reflection helpers.
static_assert(enum_name(PlainColor::Red) == std::string_view{"Red"});
static_assert(enum_name(PlainColor::Green) == std::string_view{"Green"});
static_assert(enum_name(static_cast<PlainColor>(3)) == std::nullopt);
static_assert(enum_name(static_cast<PlainColor>(3), "missing") == "missing");

static_assert(enum_from_name<PlainColor>("Blue") == PlainColor::Blue);
static_assert(enum_from_name<PlainColor>("Yellow") == std::nullopt);

static_assert(enum_cast<PlainColor>(5u) == PlainColor::Green);
static_assert(enum_cast<PlainColor>(4u) == std::nullopt);
static_assert(enum_cast<PlainColor>(-1) == std::nullopt);
static_assert(enum_cast<PlainColor>(300) == std::nullopt);

static_assert(enum_name(SignedCode::Neg) == std::string_view{"negative"});
static_assert(enum_name(SignedCode::Zero) == std::string_view{"Zero"});
static_assert(enum_name(SignedCode::Pos) == std::string_view{"positive"});
static_assert(enum_from_name<SignedCode>("negative") == SignedCode::Neg);
static_assert(enum_from_name<SignedCode>("Zero") == SignedCode::Zero);
static_assert(enum_from_name<SignedCode>("Neg") == std::nullopt);
static_assert(enum_cast<SignedCode>(-2) == SignedCode::Neg);
static_assert(enum_cast<SignedCode>(200) == std::nullopt);

// Empty strong-typedef enums stay safe and return nullopt/fallback.
static_assert(enum_name(paddr(0)) == std::nullopt);
static_assert(enum_name(Vaddr{}, "none") == "none");
static_assert(enum_cast<Paddr>(0ull) == std::nullopt);

// Compile-time verification of reflected syscall metadata.
static_assert(uapi::SYSCALL_COUNT == 15);
static_assert(uapi::SYSCALL_TABLE.size() == 15);
static_assert(uapi::syscall_name(uapi::sys::READ) == std::string_view{"sys_read"});
static_assert(uapi::syscall_name(uapi::sys::WRITE) == std::string_view{"sys_write"});
static_assert(uapi::syscall_name(uapi::sys::EXIT) == std::string_view{"sys_exit"});
static_assert(uapi::syscall_name(uapi::sys::PROC_LIST) == std::string_view{"sys_proc_list"});
static_assert(uapi::syscall_name(999999) == std::nullopt);

TEST(ReflectionTest, GenericEnumConversions) {
    EXPECT_EQ(enum_name(PlainColor::Red), "Red");
    EXPECT_EQ(enum_name(PlainColor::Green), "Green");
    EXPECT_EQ(enum_name(PlainColor::Blue), "Blue");
    EXPECT_EQ(enum_name(static_cast<PlainColor>(42)), std::nullopt);
    EXPECT_EQ(enum_name(static_cast<PlainColor>(42), "unknown"), "unknown");

    EXPECT_EQ(enum_from_name<PlainColor>("Red"), PlainColor::Red);
    EXPECT_EQ(enum_from_name<PlainColor>("Blue"), PlainColor::Blue);
    EXPECT_EQ(enum_from_name<PlainColor>("red"), std::nullopt);

    EXPECT_EQ(enum_cast<PlainColor>(0), PlainColor::Red);
    EXPECT_EQ(enum_cast<PlainColor>(9), PlainColor::Blue);
    EXPECT_EQ(enum_cast<PlainColor>(1), std::nullopt);
    EXPECT_EQ(enum_cast<PlainColor>(-1), std::nullopt);
    EXPECT_EQ(enum_cast<PlainColor>(std::numeric_limits<uint64_t>::max()), std::nullopt);

    EXPECT_EQ(enum_name(SignedCode::Neg), "negative");
    EXPECT_EQ(enum_name(SignedCode::Zero), "Zero");
    EXPECT_EQ(enum_name(SignedCode::Pos), "positive");
    EXPECT_EQ(enum_from_name<SignedCode>("positive"), SignedCode::Pos);
    EXPECT_EQ(enum_cast<SignedCode>(-2), SignedCode::Neg);
    EXPECT_EQ(enum_cast<SignedCode>(128), std::nullopt);
}

TEST(ReflectionTest, ProjectEnumLabels) {
    EXPECT_EQ(enum_name(uapi::ProcState::Alive), "alive");
    EXPECT_EQ(enum_name(uapi::ProcState::Exiting), "exiting");
    EXPECT_EQ(enum_name(uapi::ProcState::Exited), "exited");
    EXPECT_EQ(enum_cast<uapi::ProcState>(0u), uapi::ProcState::Alive);
    EXPECT_EQ(enum_cast<uapi::ProcState>(3u), std::nullopt);

    EXPECT_EQ(enum_name(console::Level::Debug), "[DEBUG] ");
    EXPECT_EQ(enum_name(console::Level::Info), "[INFO] ");
    EXPECT_EQ(enum_name(console::Level::Warn), "[WARN] ");
    EXPECT_EQ(enum_name(console::Level::Err), "[ERROR] ");

    EXPECT_EQ(elf::error_name(elf::Error::Ok), "ok");
    EXPECT_EQ(elf::error_name(elf::Error::BadMagic), "invalid ELF magic");
    EXPECT_EQ(elf::error_name(elf::Error::BadSegmentFlags),
              "invalid or non-W^X segment permissions");
    EXPECT_EQ(elf::error_name(static_cast<elf::Error>(255)), "unknown");
}

TEST(ReflectionTest, SyscallNamespaceMetadata) {
    size_t count = 0;
    size_t read_arity = 0;
    size_t exit_arity = 99;
    size_t spawn_arity = 0;

    template for(constexpr uapi::syscall_desc entry: uapi::SYSCALL_TABLE) {
        constexpr auto number = entry.number;
        constexpr auto name = entry.name();
        constexpr auto arity = entry.arity;
        ++count;
        EXPECT_EQ(uapi::syscall_name(number), name);
        if constexpr(number == uapi::sys::READ) {
            read_arity = arity;
        } else if constexpr(number == uapi::sys::EXIT) {
            exit_arity = arity;
        } else if constexpr(number == uapi::sys::SPAWN) {
            spawn_arity = arity;
        }
    }

    EXPECT_EQ(count, size_t{15});
    EXPECT_EQ(read_arity, size_t{3});
    EXPECT_EQ(exit_arity, size_t{0});
    EXPECT_EQ(spawn_arity, size_t{3});
    EXPECT_EQ(uapi::syscall_name(0), std::nullopt);
}

}  // namespace
