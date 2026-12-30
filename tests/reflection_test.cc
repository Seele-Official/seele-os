#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "arch/sbi/table.h"
#include "arch/sbi/types.h"
#include "diag/console.h"
#include "mm/addr.h"
#include "proc/elf_format.h"
#include "uapi/syscall.h"
#include "uapi/syscall_table.h"
#include "util/enum.h"
#include "util/static_str.h"
#include <gtest/gtest.h>

namespace reflection_test_types {

enum class[[= enum_format{}]] OptInStatus : uint16_t {
    Idle = 0,
    Busy[[= enum_label{"busy"}]] = 0x1a,
};

enum class[[= enum_format{"<missing>"}]] CustomFallbackEnum : uint8_t {
    Alpha = 1,
};

enum class ExternalEnum : uint8_t {
    First = 1,
    Second = 2,
};

enum class[[= enum_format{}]] OverriddenEnum : uint8_t {
    One = 1,
};

enum class[[= enum_bitmask{}]] PermFlags : uint8_t {
    None = 0,
    Read = 1,
    Write = 2,
    Exec = 4,
};

}  // namespace reflection_test_types

template <>
struct formatter<reflection_test_types::ExternalEnum> :
    enum_formatter<reflection_test_types::ExternalEnum, enum_format{"[N/A]"}> {};

template <>
struct formatter<reflection_test_types::OverriddenEnum> {
    constexpr bool parse(std::string_view spec) noexcept {
        return spec.empty();
    }

    constexpr void format(reflection_test_types::OverriddenEnum, FormatSink& out) const noexcept {
        out.write("overridden");
    }
};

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
static_assert(uapi::SYSCALL_COUNT == 31);
static_assert(uapi::SYSCALL_TABLE.size() == 31);
static_assert(uapi::syscall_name(uapi::sys::GETCWD) == std::string_view{"sys_getcwd"});
static_assert(uapi::syscall_name(uapi::sys::DUP) == std::string_view{"sys_dup"});
static_assert(uapi::syscall_name(uapi::sys::CHDIR) == std::string_view{"sys_chdir"});
static_assert(uapi::syscall_name(uapi::sys::CLOSE) == std::string_view{"sys_close"});
static_assert(uapi::syscall_name(uapi::sys::LSEEK) == std::string_view{"sys_lseek"});
static_assert(uapi::syscall_name(uapi::sys::READ) == std::string_view{"sys_read"});
static_assert(uapi::syscall_name(uapi::sys::WRITE) == std::string_view{"sys_write"});
static_assert(uapi::syscall_name(uapi::sys::PREAD) == std::string_view{"sys_pread"});
static_assert(uapi::syscall_name(uapi::sys::PWRITE) == std::string_view{"sys_pwrite"});
static_assert(uapi::syscall_name(uapi::sys::EXIT) == std::string_view{"sys_exit"});
static_assert(uapi::syscall_name(uapi::sys::PROC_LIST) == std::string_view{"sys_proc_list"});
static_assert(uapi::syscall_name(uapi::sys::DUP2) == std::string_view{"sys_dup2"});
static_assert(uapi::syscall_name(uapi::sys::OPEN) == std::string_view{"sys_open"});
static_assert(uapi::syscall_name(uapi::sys::MKDIR) == std::string_view{"sys_mkdir"});
static_assert(uapi::syscall_name(uapi::sys::STAT) == std::string_view{"sys_stat"});
static_assert(uapi::syscall_name(uapi::sys::FSTAT) == std::string_view{"sys_fstat"});
static_assert(uapi::syscall_name(uapi::sys::READDIR) == std::string_view{"sys_readdir"});
static_assert(uapi::syscall_name(uapi::sys::REMOVE) == std::string_view{"sys_remove"});
static_assert(uapi::syscall_name(uapi::sys::RENAME) == std::string_view{"sys_rename"});
static_assert(uapi::syscall_name(uapi::sys::TRUNCATE) == std::string_view{"sys_truncate"});
static_assert(uapi::syscall_name(uapi::sys::FTRUNCATE) == std::string_view{"sys_ftruncate"});
static_assert(uapi::syscall_name(999999) == std::nullopt);
static_assert(uapi::sys::CLOSE == 57);
static_assert(uapi::sys::OPEN == 1009);
static_assert(uapi::sys::FTRUNCATE == 1017);

// Compile-time verification of reflected SBI metadata.
static_assert(sbi::SBI_CALL_COUNT == 22);
static_assert(sbi::SBI_TABLE.size() == 22);
static_assert(sbi::call_name(sbi::eid::BASE, 0) == std::string_view{"sbi_get_spec_version"});
static_assert(sbi::call_name(sbi::eid::BASE, 6) == std::string_view{"sbi_get_mimpid"});
static_assert(sbi::call_name(sbi::eid::TIME, 0) == std::string_view{"sbi_set_timer"});
static_assert(sbi::call_name(sbi::eid::IPI, 0) == std::string_view{"sbi_send_ipi"});
static_assert(sbi::call_name(sbi::eid::RFNC, 0) == std::string_view{"sbi_remote_fence_i"});
static_assert(sbi::call_name(sbi::eid::RFNC, 2) == std::string_view{"sbi_remote_sfence_vma_asid"});
static_assert(sbi::call_name(sbi::eid::HSM, 0) == std::string_view{"sbi_hart_start"});
static_assert(sbi::call_name(sbi::eid::HSM, 3) == std::string_view{"sbi_hart_suspend"});
static_assert(sbi::call_name(sbi::eid::SRST, 0) == std::string_view{"sbi_system_reset"});
static_assert(sbi::call_name(sbi::eid::DBCN, 2) ==
              std::string_view{"sbi_debug_console_write_byte"});
static_assert(sbi::call_name(sbi::eid::FWFT, 0) == std::string_view{"sbi_fwft_set"});
static_assert(sbi::call_name(sbi::eid::FWFT, 1) == std::string_view{"sbi_fwft_get"});
static_assert(sbi::call_name(sbi::eid::FWFT, 99) == std::nullopt);
static_assert(sbi::call_name(0xdeadbeefull, 0) == std::nullopt);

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
    size_t open_arity = 0;
    size_t rename_arity = 0;
    size_t dup2_arity = 0;
    size_t lseek_arity = 0;
    size_t pread_arity = 0;
    size_t getcwd_arity = 0;

    template for(constexpr uapi::syscall_desc entry: uapi::SYSCALL_TABLE) {
        constexpr auto number = entry.number;
        constexpr auto name = entry.name();
        constexpr size_t arity = std::meta::parameters_of(entry.fn).size();
        ++count;
        EXPECT_EQ(uapi::syscall_name(number), name);
        if constexpr(number == uapi::sys::READ) {
            read_arity = arity;
        } else if constexpr(number == uapi::sys::EXIT) {
            exit_arity = arity;
        } else if constexpr(number == uapi::sys::SPAWN) {
            spawn_arity = arity;
        } else if constexpr(number == uapi::sys::OPEN) {
            open_arity = arity;
        } else if constexpr(number == uapi::sys::RENAME) {
            rename_arity = arity;
        } else if constexpr(number == uapi::sys::DUP2) {
            dup2_arity = arity;
        } else if constexpr(number == uapi::sys::LSEEK) {
            lseek_arity = arity;
        } else if constexpr(number == uapi::sys::PREAD) {
            pread_arity = arity;
        } else if constexpr(number == uapi::sys::GETCWD) {
            getcwd_arity = arity;
        }
    }

    EXPECT_EQ(count, size_t{31});
    EXPECT_EQ(read_arity, size_t{3});
    EXPECT_EQ(exit_arity, size_t{0});
    EXPECT_EQ(spawn_arity, size_t{3});
    EXPECT_EQ(open_arity, size_t{4});
    EXPECT_EQ(rename_arity, size_t{4});
    EXPECT_EQ(dup2_arity, size_t{2});
    EXPECT_EQ(lseek_arity, size_t{3});
    EXPECT_EQ(pread_arity, size_t{4});
    EXPECT_EQ(getcwd_arity, size_t{2});
    EXPECT_EQ(uapi::syscall_name(0), std::nullopt);
    EXPECT_EQ(uapi::syscall_name(1001), std::nullopt);
}

TEST(ReflectionTest, SbiNamespaceMetadata) {
    size_t count = 0;
    size_t spec_version_arity = 99;
    size_t hart_start_arity = 0;
    size_t sfence_asid_arity = 0;
    size_t fwft_set_arity = 0;
    size_t fwft_get_arity = 0;

    template for(constexpr sbi::call_desc entry: sbi::SBI_TABLE) {
        constexpr auto eid = entry.eid;
        constexpr auto fid = entry.fid;
        constexpr auto name = entry.name();
        constexpr size_t arity = std::meta::parameters_of(entry.fn).size();
        ++count;
        EXPECT_EQ(sbi::call_name(eid, fid), name);
        if constexpr(eid == sbi::eid::BASE && fid == 0) {
            spec_version_arity = arity;
        } else if constexpr(eid == sbi::eid::HSM && fid == 0) {
            hart_start_arity = arity;
        } else if constexpr(eid == sbi::eid::RFNC && fid == 2) {
            sfence_asid_arity = arity;
        } else if constexpr(eid == sbi::eid::FWFT && fid == 0) {
            fwft_set_arity = arity;
        } else if constexpr(eid == sbi::eid::FWFT && fid == 1) {
            fwft_get_arity = arity;
        }
    }

    EXPECT_EQ(count, size_t{22});
    EXPECT_EQ(spec_version_arity, size_t{0});
    EXPECT_EQ(hart_start_arity, size_t{3});
    EXPECT_EQ(sfence_asid_arity, size_t{5});
    EXPECT_EQ(fwft_set_arity, size_t{3});
    EXPECT_EQ(fwft_get_arity, size_t{1});
    EXPECT_EQ(sbi::call_name(sbi::eid::BASE, 7), std::nullopt);

    static_assert(formattable<sbi::Error>);
    EXPECT_EQ(enum_name(sbi::Error::Success), "SBI_SUCCESS");
    EXPECT_EQ(enum_name(sbi::Error::NotSupported), "SBI_ERR_NOT_SUPPORTED");
    EXPECT_EQ(enum_name(sbi::Error::DeniedLocked), "SBI_ERR_DENIED_LOCKED");

    static_assert(BitmaskEnum<sbi::FwftFlags>);
    EXPECT_TRUE(has_flag(sbi::FwftFlags::Lock, sbi::FwftFlags::Lock));
    EXPECT_FALSE(has_flag(sbi::FwftFlags::None, sbi::FwftFlags::Lock));
}

TEST(ReflectionTest, EnumFormatters) {
    using reflection_test_types::CustomFallbackEnum;
    using reflection_test_types::ExternalEnum;
    using reflection_test_types::OptInStatus;
    using reflection_test_types::OverriddenEnum;

    class StringSink final : public FormatSink {
    public:
        void write(std::string_view text) noexcept override {
            output.append(text.data(), text.size());
        }

        std::string output;
    };

    // Opt-in policy: plain unannotated enums are not formattable.
    static_assert(!formattable<PlainColor>);
    static_assert(!formattable<SignedCode>);
    static_assert(formattable<OptInStatus>);
    static_assert(formattable<CustomFallbackEnum>);
    static_assert(formattable<ExternalEnum>);
    static_assert(formattable<OverriddenEnum>);
    static_assert(formattable<console::Level>);
    static_assert(formattable<elf::Error>);
    static_assert(formattable<uapi::ProcState>);

    // Annotated enum: default name, enum_label, alignment/width, integer specs, fallback.
    StringSink sink;
    const size_t n1 = format_to(sink,
                                "{}|{}|{:<10}|{:*^10s}|{:d}|{:#x}|{:04X}|{}",
                                OptInStatus::Idle,
                                OptInStatus::Busy,
                                OptInStatus::Busy,
                                OptInStatus::Idle,
                                OptInStatus::Busy,
                                OptInStatus::Busy,
                                OptInStatus::Busy,
                                static_cast<OptInStatus>(99));
    EXPECT_EQ(n1, sink.output.size());
    EXPECT_EQ(sink.output, "Idle|busy|busy      |***Idle***|26|0x1a|001A|unknown");

    // Runtime vformat_to rejects invalid specs (e.g. :04 without integer type, :c).
    sink.output.clear();
    EXPECT_EQ(
        vformat_to(sink, "{:04}|{:c}", make_format_args(OptInStatus::Idle, OptInStatus::Idle)),
        size_t{10});
    EXPECT_EQ(sink.output, "{:04}|{:c}");

    // Custom fallback, manual enum_formatter opt-in, and full specialization override.
    sink.output.clear();
    format_to(sink,
              "{}|{}|{}|{}|{}",
              CustomFallbackEnum::Alpha,
              static_cast<CustomFallbackEnum>(9),
              ExternalEnum::First,
              static_cast<ExternalEnum>(9),
              OverriddenEnum::One);
    EXPECT_EQ(sink.output, "Alpha|<missing>|First|[N/A]|overridden");

    // Project enums annotated with [[= enum_format...]].
    sink.output.clear();
    format_to(sink,
              "{}|{}|{}|{}|{:<8}|{}",
              console::Level::Warn,
              static_cast<console::Level>(99),
              elf::Error::BadMagic,
              static_cast<elf::Error>(99),
              uapi::ProcState::Alive,
              static_cast<uapi::ProcState>(99));
    EXPECT_EQ(sink.output, "[WARN] |[UNKNOWN] |invalid ELF magic|unknown|alive   |unknown");

    // Compile-time consteval formatting via format_staticstr.
    constexpr auto built = format_staticstr("{}|{:d}|{:#x}|{}|{}",
                                            OptInStatus::Busy,
                                            OptInStatus::Busy,
                                            OptInStatus::Busy,
                                            static_cast<CustomFallbackEnum>(0),
                                            OverriddenEnum::One);
    static_assert(built == "busy|26|0x1a|<missing>|overridden");
    EXPECT_EQ(built.view(), "busy|26|0x1a|<missing>|overridden");
}

TEST(ReflectionTest, EnumBitmaskOperators) {
    using reflection_test_types::PermFlags;

    static_assert(BitmaskEnum<PermFlags>);
    static_assert(!BitmaskEnum<PlainColor>);
    static_assert((PermFlags::Read | PermFlags::Write) == static_cast<PermFlags>(3));
    static_assert(((PermFlags::Read | PermFlags::Write) & PermFlags::Read) == PermFlags::Read);
    static_assert((PermFlags::Read ^ PermFlags::Write) == static_cast<PermFlags>(3));
    static_assert((~PermFlags::None) == static_cast<PermFlags>(0xffu));
    static_assert(has_flag(PermFlags::Read | PermFlags::Exec, PermFlags::Exec));
    static_assert(!has_flag(PermFlags::Read, PermFlags::Write));

    PermFlags flags = PermFlags::None;
    flags |= PermFlags::Read | PermFlags::Write;
    EXPECT_TRUE(has_flag(flags, PermFlags::Read));
    EXPECT_TRUE(has_flag(flags, PermFlags::Write));
    EXPECT_FALSE(has_flag(flags, PermFlags::Exec));

    flags &= ~PermFlags::Write;
    EXPECT_EQ(flags, PermFlags::Read);

    flags ^= PermFlags::Read | PermFlags::Exec;
    EXPECT_EQ(flags, PermFlags::Exec);
}

}  // namespace
