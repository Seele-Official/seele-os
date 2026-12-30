// Platform boot discovery (platform/platform.h).

#include "platform/platform.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "arch/sbi/sbi.h"
#include "dev/power.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "fdt/fdt.h"
#include "fdt/riscv.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "platform/device.h"
#include "platform/early_console.h"

namespace platform {
namespace {

class SbiPower final : public dev::PowerDevice {
public:
    constexpr SbiPower() noexcept = default;

    void poweroff(uint16_t code) noexcept override {
        const sbi::ResetReason reason =
            code == 0 ? sbi::ResetReason::NoReason : sbi::ResetReason::SystemFailure;
        (void)sbi::srst::system_reset(sbi::ResetType::Shutdown, reason);
    }
};

constinit SbiPower g_sbi_power;

// Kernel-lifetime storage owned here so `platform::Device` offsets and borrowed
// string_views remain valid forever without leaking `fdt::Tree` into `kmain.cc`.
fdt::Tree g_tree;
Info g_info;

void add_usable(PhysRangeSet<MAX_REGIONS>& dst, phys_range range, bool& overflowed) noexcept {
    if(range.size == 0) {
        return;
    }
    if(!range_fits(range.base, range.size)) {
        LOG_WARN("platform: dropping usable region {}+{:#018x}: it wraps the address space",
                 range.base,
                 range.size);
        return;
    }
    if(!dst.insert(range)) {
        overflowed = true;
    }
}

void add_required(PhysRangeSet<MAX_REGIONS>& dst, phys_range range, const char* name) noexcept {
    if(range.size == 0) {
        return;
    }
    if(!range_fits(range.base, range.size)) {
        SEELE_PANIC("platform: {} memory region {}+{:#018x} wraps the address space",
                    name,
                    range.base,
                    range.size);
    }
    if(!dst.insert(range)) {
        SEELE_PANIC("platform: more than {} {} memory regions (raise SEELE_MAX_REGIONS)",
                    MAX_REGIONS,
                    name);
    }
}

void collect_memory(const fdt::Tree& tree,
                    Paddr dtb,
                    PhysRangeSet<MAX_REGIONS>& usable,
                    PhysRangeSet<MAX_REGIONS>& reserved,
                    PhysRangeSet<MAX_REGIONS>& no_map,
                    bool& usable_overflow) noexcept {
    // Reserve the DTB blob first so borrowed string_views remain backed.
    if(to_uint64(dtb) != 0 && tree.size() != 0) {
        add_required(reserved, phys_range{dtb, tree.size()}, "reserved");
    }

    tree.walk<SEELE_FDT_MAX_DEPTH>(
        [&](fdt::Node node, std::span<const fdt::Node> ancestors) noexcept {
            if(const auto type = node.property("device_type").string(); type && *type == "memory") {
                for(const fdt::addr_range bank: node.regs(ancestors)) {
                    add_usable(usable, phys_range{paddr(bank.base), bank.size}, usable_overflow);
                }
            }
            return fdt::WalkAction::Continue;
        });

    for(const fdt::addr_range entry: tree.reserved_regions()) {
        add_required(reserved, phys_range{paddr(entry.base), entry.size}, "reserved");
    }

    if(const fdt::Node reserved_memory = tree.find("/reserved-memory");
       reserved_memory && reserved_memory.enabled()) {
        for(const fdt::Node child: reserved_memory.children()) {
            if(!child.enabled()) {
                continue;
            }
            const bool is_no_map = child.property("no-map").boolean();
            for(const fdt::addr_range entry: child.regs()) {
                const phys_range phys{paddr(entry.base), entry.size};
                add_required(reserved, phys, "reserved");
                if(is_no_map) {
                    add_required(no_map, phys, "no-map");
                }
            }
        }
    }

    if(const fdt::Node chosen = tree.find("/chosen")) {
        const auto start = chosen.property("linux,initrd-start").u32_or_u64();
        const auto end = chosen.property("linux,initrd-end").u32_or_u64();
        if(start && end && *end > *start) {
            add_required(reserved, phys_range{paddr(*start), *end - *start}, "reserved");
        }
    }

    // The DTB must remain readable through the kernel direct map so borrowed
    // string_views and FDT lookups stay valid for the kernel's lifetime.
    if(to_uint64(dtb) != 0 && tree.size() != 0) {
        const phys_range dtb_cover = page_aligned_cover(dtb, tree.size());
        const Paddr dtb_end = range_end(dtb_cover.base, dtb_cover.size);
        for(const phys_range entry: no_map) {
            const phys_range cover = page_aligned_cover(entry.base, entry.size);
            if(ranges_overlap(dtb_cover.base,
                              dtb_end,
                              cover.base,
                              range_end(cover.base, cover.size))) {
                SEELE_PANIC("platform: no-map region {}+{:#018x} overlaps DTB {}+{:#018x}",
                            entry.base,
                            entry.size,
                            dtb,
                            tree.size());
            }
        }
    }
}

}  // namespace

const Info& init(Paddr dtb, uint64_t boot_hartid) noexcept {
    g_info = Info{};
    g_info.m_boot_hartid = boot_hartid;

    // Attach OpenSBI early console and power control before touching the DTB so
    // an invalid-DTB panic can still report diagnostics and shut down cleanly.
    (void)attach_early_console();
    if(sbi::base::probe_extension(sbi::eid::SRST)) {
        dev::attach(g_sbi_power);
    }

    // Bind the DTB through its direct-map alias before validation or discovery.
    g_tree = fdt::Tree{to_pointer<const std::byte>(vm::k::p2v(dtb))};

    SEELE_ASSERT(g_tree.valid(), "fdt: invalid device tree, no devices discovered");

    enumerate_devices(g_tree);

    bool usable_overflow = false;
    collect_memory(g_tree,
                   dtb,
                   g_info.m_memory.m_usable,
                   g_info.m_memory.m_reserved,
                   g_info.m_memory.m_no_map,
                   usable_overflow);

    bool hart_overflow = false;
    bool boot_hart_present = false;
    bool slot_sstc[MAX_HARTS]{};
    if(const fdt::Node cpus = g_tree.find("/cpus")) {
        if(const auto timebase = cpus.property("timebase-frequency").u32()) {
            g_info.m_timebase_frequency = *timebase;
        } else if(const auto root_tb = g_tree.root().property("timebase-frequency").u32()) {
            g_info.m_timebase_frequency = *root_tb;
        }

        for(const fdt::Node child: cpus.children()) {
            if(child.basename() != "cpu" || !child.enabled()) {
                continue;
            }
            const auto hartid = child.reg_address();
            if(!hartid) {
                continue;
            }

            // Skip duplicate enabled CPU entries with the same hartid.
            bool duplicate = false;
            for(size_t i = 0; i < g_info.m_hart_count; ++i) {
                if(g_info.m_harts[i].hartid == *hartid) {
                    duplicate = true;
                    break;
                }
            }
            if(duplicate) {
                continue;
            }

            const std::string_view isa =
                child.property("riscv,isa").string().value_or(std::string_view{});
            const bool has_sstc = fdt::riscv::cpu_node_has_extension(child, "sstc");
            const bool is_boot = (*hartid == boot_hartid);
            if(g_info.m_hart_count < MAX_HARTS) {
                slot_sstc[g_info.m_hart_count] = has_sstc;
                g_info.m_harts[g_info.m_hart_count++] = hart_desc{
                    .hartid = *hartid,
                    .isa = isa,
                };
                if(is_boot) {
                    boot_hart_present = true;
                }
            } else {
                hart_overflow = true;
                if(is_boot && !boot_hart_present && g_info.m_hart_count > 0) {
                    slot_sstc[g_info.m_hart_count - 1] = has_sstc;
                    g_info.m_harts[g_info.m_hart_count - 1] = hart_desc{
                        .hartid = *hartid,
                        .isa = isa,
                    };
                    boot_hart_present = true;
                }
            }
        }
    }
    bool all_kept_sstc = boot_hart_present && (g_info.m_hart_count > 0);
    for(size_t i = 0; i < g_info.m_hart_count && all_kept_sstc; ++i) {
        all_kept_sstc = all_kept_sstc && slot_sstc[i];
    }
    g_info.m_has_sstc = all_kept_sstc;

    if(const fdt::Node chosen = g_tree.find("/chosen")) {
        g_info.m_cmdline = chosen.property("bootargs").string().value_or(std::string_view{});
    }

    if(usable_overflow) {
        LOG_WARN("platform: more than {} usable memory regions, some regions were dropped",
                 MAX_REGIONS);
    }
    if(hart_overflow) {
        LOG_WARN("platform: more than {} harts, the tail was dropped", MAX_HARTS);
    }

    return g_info;
}

const Info& info() noexcept {
    return g_info;
}

}  // namespace platform
