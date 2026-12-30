#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <libfdt.h>

#include "fdt/fdt.h"
#include "fdt/riscv.h"
#include <gtest/gtest.h>

namespace {

constexpr std::string_view kQemu820VirtIsa =
    "rv64imafdch_zicbom_zicboz_zicntr_zicsr_zifencei_zihintntl_zihintpause_zihpm_zawrs_zfa_zca_" "zcd_zba_zbb_zbc_zbs_sstc_svadu";

[[nodiscard]] int prop_cells(void* fdt, const char* name, std::initializer_list<uint32_t> cells) {
    std::vector<fdt32_t> be;
    be.reserve(cells.size());
    for(uint32_t cell: cells) {
        be.push_back(cpu_to_fdt32(cell));
    }
    return fdt_property(fdt, name, be.data(), static_cast<int>(be.size() * sizeof(fdt32_t)));
}

[[nodiscard]] int prop_cells_vec(void* fdt, const char* name, const std::vector<uint32_t>& cells) {
    std::vector<fdt32_t> be;
    be.reserve(cells.size());
    for(uint32_t cell: cells) {
        be.push_back(cpu_to_fdt32(cell));
    }
    return fdt_property(fdt, name, be.data(), static_cast<int>(be.size() * sizeof(fdt32_t)));
}

[[nodiscard]] int prop_strings(void* fdt,
                               const char* name,
                               std::initializer_list<std::string_view> values) {
    std::vector<char> buf;
    for(std::string_view s: values) {
        buf.insert(buf.end(), s.begin(), s.end());
        buf.push_back('\0');
    }
    return fdt_property(fdt, name, buf.data(), static_cast<int>(buf.size()));
}

void check_fdt(int err) {
    EXPECT_EQ(err, 0) << fdt_strerror(err);
}

struct CpuSpec {
    uint32_t hartid;
    uint32_t intc_phandle;
    const char* cpu_status = nullptr;
    const char* intc_status = nullptr;
    uint32_t interrupt_cells = 1;
    std::string_view isa = {};
    std::initializer_list<std::string_view> isa_extensions = {};
    bool has_isa_extensions_prop = false;
};

[[nodiscard]] std::vector<std::byte>
    build_dtb(const std::vector<CpuSpec>& cpus,
              bool include_plic = true,
              const std::vector<uint32_t>& interrupts_extended = {},
              bool include_interrupts_extended = true) {
    std::vector<std::byte> buf(8192);
    void* fdt = buf.data();

    check_fdt(fdt_create(fdt, static_cast<int>(buf.size())));
    check_fdt(fdt_finish_reservemap(fdt));

    check_fdt(fdt_begin_node(fdt, ""));
    check_fdt(fdt_property_u32(fdt, "#address-cells", 2));
    check_fdt(fdt_property_u32(fdt, "#size-cells", 2));

    check_fdt(fdt_begin_node(fdt, "cpus"));
    check_fdt(fdt_property_u32(fdt, "#address-cells", 1));
    check_fdt(fdt_property_u32(fdt, "#size-cells", 0));

    for(const CpuSpec& cpu: cpus) {
        const std::string node_name = "cpu@" + std::to_string(cpu.hartid);
        check_fdt(fdt_begin_node(fdt, node_name.c_str()));
        check_fdt(prop_cells(fdt, "reg", {cpu.hartid}));
        if(cpu.cpu_status != nullptr) {
            check_fdt(fdt_property_string(fdt, "status", cpu.cpu_status));
        }
        if(!cpu.isa.empty()) {
            const std::string isa_str{cpu.isa};
            check_fdt(fdt_property_string(fdt, "riscv,isa", isa_str.c_str()));
        }
        if(cpu.has_isa_extensions_prop || cpu.isa_extensions.size() > 0) {
            check_fdt(prop_strings(fdt, "riscv,isa-extensions", cpu.isa_extensions));
        }

        if(cpu.intc_phandle != 0) {
            check_fdt(fdt_begin_node(fdt, "interrupt-controller"));
            check_fdt(fdt_property(fdt, "interrupt-controller", nullptr, 0));
            check_fdt(fdt_property_u32(fdt, "#interrupt-cells", cpu.interrupt_cells));
            check_fdt(prop_strings(fdt, "compatible", {"riscv,cpu-intc"}));
            check_fdt(fdt_property_u32(fdt, "phandle", cpu.intc_phandle));
            if(cpu.intc_status != nullptr) {
                check_fdt(fdt_property_string(fdt, "status", cpu.intc_status));
            }
            check_fdt(fdt_end_node(fdt));  // interrupt-controller
        }

        check_fdt(fdt_end_node(fdt));  // cpu@N
    }
    check_fdt(fdt_end_node(fdt));  // cpus

    if(include_plic) {
        check_fdt(fdt_begin_node(fdt, "soc"));
        check_fdt(fdt_property_u32(fdt, "#address-cells", 2));
        check_fdt(fdt_property_u32(fdt, "#size-cells", 2));

        check_fdt(fdt_begin_node(fdt, "plic@c000000"));
        check_fdt(prop_strings(fdt, "compatible", {"sifive,plic-1.0.0", "riscv,plic0"}));
        if(include_interrupts_extended) {
            check_fdt(prop_cells_vec(fdt, "interrupts-extended", interrupts_extended));
        }
        check_fdt(fdt_end_node(fdt));  // plic@c000000

        check_fdt(fdt_end_node(fdt));  // soc
    }

    check_fdt(fdt_end_node(fdt));  // root
    check_fdt(fdt_finish(fdt));
    buf.resize(fdt_totalsize(fdt));
    return buf;
}

// ---------- isa_string_has_extension ----------

TEST(FdtRiscvIsaTest, Qemu820VirtIsaStringMatchesExpectedExtensions) {
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(kQemu820VirtIsa, "sstc"));
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(kQemu820VirtIsa, "svadu"));
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(kQemu820VirtIsa, "zicsr"));
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(kQemu820VirtIsa, "zicbom"));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension(kQemu820VirtIsa, "svpbmt"));
}

TEST(FdtRiscvIsaTest, StripsVersionSuffixWithoutCorruptingDigitsInName) {
    constexpr std::string_view isa = "rv64imafdc_sstc1p0_sv39";
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(isa, "sstc"));
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(isa, "sv39"));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension(isa, "sv"));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension(isa, "sstc1p0"));
}

TEST(FdtRiscvIsaTest, MatchesCaseInsensitively) {
    constexpr std::string_view isa = "RV64IMAFDC_SSTC";
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(isa, "sstc"));
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(isa, "SSTC"));
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension(isa, "SsTc"));
}

TEST(FdtRiscvIsaTest, RejectsPartialAndBaseOnlyMatches) {
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension("rv64imafdc_sstcx_xsstc", "sstc"));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension("rv64imafdc", "imafdc"));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension("rv64imafdc", "c"));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension("rv64imafdc", "sstc"));
}

TEST(FdtRiscvIsaTest, HandlesEmptyInputsAndExtraUnderscores) {
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension("", "sstc"));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension(kQemu820VirtIsa, ""));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension("", ""));

    EXPECT_TRUE(fdt::riscv::isa_string_has_extension("rv64imafdc___sstc__", "sstc"));
    EXPECT_TRUE(fdt::riscv::isa_string_has_extension("rv64imafdc__svadu___sstc", "sstc"));
    EXPECT_FALSE(fdt::riscv::isa_string_has_extension("rv64imafdc___", "sstc"));
}

// ---------- cpu_node_has_extension ----------

TEST(FdtRiscvIsaTest, CpuNodePrefersRiscvIsaExtensionsList) {
    const auto blob = build_dtb({
        CpuSpec{
                .hartid = 0,
                .intc_phandle = 0,
                .isa = "rv64imafdc_svpbmt",
                .isa_extensions = {"i", "m", "a", "f", "d", "c", "sstc"},
                .has_isa_extensions_prop = true,
                },
        CpuSpec{
                .hartid = 1,
                .intc_phandle = 0,
                .isa = kQemu820VirtIsa,
                .isa_extensions = {"i", "m", "a", "f", "d", "c"},
                .has_isa_extensions_prop = true,
                },
    });
    const fdt::Tree tree{blob.data()};
    ASSERT_TRUE(tree.valid());

    const fdt::Node cpu0 = tree.find("/cpus/cpu@0");
    ASSERT_TRUE(cpu0.valid());
    EXPECT_TRUE(fdt::riscv::cpu_node_has_extension(cpu0, "sstc"));
    EXPECT_TRUE(fdt::riscv::cpu_node_has_extension(cpu0, "SSTC"));
    EXPECT_FALSE(fdt::riscv::cpu_node_has_extension(cpu0, "svpbmt"));

    // riscv,isa-extensions is authoritative when present, even if riscv,isa lists sstc.
    const fdt::Node cpu1 = tree.find("/cpus/cpu@1");
    ASSERT_TRUE(cpu1.valid());
    EXPECT_FALSE(fdt::riscv::cpu_node_has_extension(cpu1, "sstc"));
    EXPECT_TRUE(fdt::riscv::cpu_node_has_extension(cpu1, "c"));
}

TEST(FdtRiscvIsaTest, CpuNodeFallsBackToRiscvIsaAndHandlesMissingOrInvalid) {
    const auto blob = build_dtb({
        CpuSpec{
                .hartid = 0,
                .intc_phandle = 0,
                .isa = kQemu820VirtIsa,
                },
        CpuSpec{
                .hartid = 1,
                .intc_phandle = 0,
                },
    });
    const fdt::Tree tree{blob.data()};
    ASSERT_TRUE(tree.valid());

    const fdt::Node cpu0 = tree.find("/cpus/cpu@0");
    ASSERT_TRUE(cpu0.valid());
    EXPECT_TRUE(fdt::riscv::cpu_node_has_extension(cpu0, "sstc"));
    EXPECT_FALSE(fdt::riscv::cpu_node_has_extension(cpu0, "svpbmt"));
    EXPECT_FALSE(fdt::riscv::cpu_node_has_extension(cpu0, ""));

    const fdt::Node cpu1 = tree.find("/cpus/cpu@1");
    ASSERT_TRUE(cpu1.valid());
    EXPECT_FALSE(fdt::riscv::cpu_node_has_extension(cpu1, "sstc"));

    EXPECT_FALSE(fdt::riscv::cpu_node_has_extension(fdt::Node{}, "sstc"));
}

// ---------- resolve_plic_context ----------

TEST(FdtRiscvPlicTest, StandardFourHartQemuVirtLayout) {
    const auto blob = build_dtb(
        {
            CpuSpec{.hartid = 0, .intc_phandle = 10},
            CpuSpec{.hartid = 1, .intc_phandle = 11},
            CpuSpec{.hartid = 2, .intc_phandle = 12},
            CpuSpec{.hartid = 3, .intc_phandle = 13},
    },
        true,
        {10, 11, 10, 9, 11, 11, 11, 9, 12, 11, 12, 9, 13, 11, 13, 9});
    const fdt::Tree tree{blob.data()};
    ASSERT_TRUE(tree.valid());
    const fdt::Node plic = tree.find("/soc/plic");
    ASSERT_TRUE(plic.valid());

    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 0), std::optional<uint32_t>{1});
    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 1), std::optional<uint32_t>{3});
    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 2), std::optional<uint32_t>{5});
    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 3), std::optional<uint32_t>{7});
    EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 4).has_value());

    // Verify explicit M-mode external interrupt code (11) lookup as well.
    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 0, 11), std::optional<uint32_t>{0});
}

TEST(FdtRiscvPlicTest, AsymmetricMonitorCoreTopology) {
    // SiFive FU740 style: hart 0 has M-mode only, harts 1..2 have M+S contexts.
    const auto blob = build_dtb(
        {
            CpuSpec{.hartid = 0, .intc_phandle = 10},
            CpuSpec{.hartid = 1, .intc_phandle = 11},
            CpuSpec{.hartid = 2, .intc_phandle = 12},
    },
        true,
        {10, 11, 11, 11, 11, 9, 12, 11, 12, 9});
    const fdt::Tree tree{blob.data()};
    ASSERT_TRUE(tree.valid());
    const fdt::Node plic = tree.find("/soc/plic");
    ASSERT_TRUE(plic.valid());

    EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 0).has_value());
    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 1), std::optional<uint32_t>{2});
    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 2), std::optional<uint32_t>{4});
}

TEST(FdtRiscvPlicTest, PlaceholderZeroPhandleShiftsContextIndices) {
    const auto blob = build_dtb(
        {
            CpuSpec{.hartid = 0, .intc_phandle = 10},
            CpuSpec{.hartid = 1, .intc_phandle = 11},
    },
        true,
        {0, 10, 11, 10, 9, 0, 11, 11, 11, 9});
    const fdt::Tree tree{blob.data()};
    ASSERT_TRUE(tree.valid());
    const fdt::Node plic = tree.find("/soc/plic");
    ASSERT_TRUE(plic.valid());

    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 0), std::optional<uint32_t>{2});
    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 1), std::optional<uint32_t>{5});
}

TEST(FdtRiscvPlicTest, DisabledCpuOrDisabledIntcAreIgnored) {
    const auto blob = build_dtb(
        {
            CpuSpec{.hartid = 0, .intc_phandle = 10, .cpu_status = "disabled" },
            CpuSpec{.hartid = 1, .intc_phandle = 11, .intc_status = "disabled"},
            CpuSpec{.hartid = 2, .intc_phandle = 12, .cpu_status = "okay"     },
    },
        true,
        {10, 11, 10, 9, 11, 11, 11, 9, 12, 11, 12, 9});
    const fdt::Tree tree{blob.data()};
    ASSERT_TRUE(tree.valid());
    const fdt::Node plic = tree.find("/soc/plic");
    ASSERT_TRUE(plic.valid());

    EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 0).has_value());
    EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 1).has_value());
    EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 2), std::optional<uint32_t>{5});
}

TEST(FdtRiscvPlicTest, MissingOrMalformedInterruptsExtendedReturnsNullopt) {
    // Missing interrupts-extended property.
    {
        const auto blob = build_dtb(
            {
                CpuSpec{.hartid = 0, .intc_phandle = 10}
        },
            true,
            {},
            false);
        const fdt::Tree tree{blob.data()};
        ASSERT_TRUE(tree.valid());
        const fdt::Node plic = tree.find("/soc/plic");
        ASSERT_TRUE(plic.valid());
        EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 0).has_value());
        EXPECT_FALSE(fdt::riscv::resolve_plic_context(fdt::Tree{nullptr}, plic, 0).has_value());
        EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, fdt::Node{}, 0).has_value());
    }

    // Invalid/unknown phandle stops parsing cleanly.
    {
        const auto blob = build_dtb(
            {
                CpuSpec{.hartid = 0, .intc_phandle = 10}
        },
            true,
            {0xdead, 11, 10, 9});
        const fdt::Tree tree{blob.data()};
        ASSERT_TRUE(tree.valid());
        const fdt::Node plic = tree.find("/soc/plic");
        ASSERT_TRUE(plic.valid());
        EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 0).has_value());
    }

    // Truncated cell after valid phandle.
    {
        const auto blob = build_dtb(
            {
                CpuSpec{.hartid = 0, .intc_phandle = 10}
        },
            true,
            {10});
        const fdt::Tree tree{blob.data()};
        ASSERT_TRUE(tree.valid());
        const fdt::Node plic = tree.find("/soc/plic");
        ASSERT_TRUE(plic.valid());
        EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 0).has_value());
    }

    // Multi-cell foreign interrupt controller (#interrupt-cells == 2) is skipped
    // accurately without matching a 1-cell riscv,cpu-intc context.
    {
        const auto blob = build_dtb(
            {
                CpuSpec{.hartid = 0, .intc_phandle = 10, .interrupt_cells = 2},
                CpuSpec{.hartid = 1, .intc_phandle = 11, .interrupt_cells = 1},
        },
            true,
            {10, 9, 0, 11, 11, 11, 9});
        const fdt::Tree tree{blob.data()};
        ASSERT_TRUE(tree.valid());
        const fdt::Node plic = tree.find("/soc/plic");
        ASSERT_TRUE(plic.valid());
        EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 0).has_value());
        EXPECT_EQ(fdt::riscv::resolve_plic_context(tree, plic, 1), std::optional<uint32_t>{2});
    }

    // Invalid #interrupt-cells (0 or > 4) aborts parsing cleanly.
    for(const uint32_t bad_cells: {0u, 5u}) {
        const auto blob = build_dtb(
            {
                CpuSpec{.hartid = 0, .intc_phandle = 10, .interrupt_cells = bad_cells},
                CpuSpec{.hartid = 1, .intc_phandle = 11, .interrupt_cells = 1        },
        },
            true,
            {10, 9, 11, 9});
        const fdt::Tree tree{blob.data()};
        ASSERT_TRUE(tree.valid());
        const fdt::Node plic = tree.find("/soc/plic");
        ASSERT_TRUE(plic.valid());
        EXPECT_FALSE(fdt::riscv::resolve_plic_context(tree, plic, 1).has_value());
    }
}

}  // namespace
