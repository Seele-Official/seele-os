#pragma once

// Platform boot discovery: physical memory map, CPU topology, timebase, and
// device enumeration from the firmware DTB.
//
// `platform::init()` is the single boot-time entry point that binds the
// firmware DTB into the kernel-lifetime `fdt::Tree` and populates the
// kernel-lifetime `platform::Info` (including its `DeviceTable`). Early SBI
// console and power fallbacks live separately in `platform/early.h`.
//
// Borrowed `std::string_view` values inside `Info` point into the DTB blob.
// They remain valid for the kernel's lifetime because `init()` records the DTB
// range in `MemoryMap::reserved()` first so `phymem` never hands those pages
// out.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "arch/hart.h"
#include "mm/addr.h"
#include "platform/device.h"

namespace platform {

// Fixed capacity for each sorted list (usable / reserved / no_map) in
// `MemoryMap` (-DSEELE_MAX_REGIONS). Shared with `phymem::init()` and
// `vm::k::init()`.
#ifndef SEELE_MAX_REGIONS
#error "SEELE_MAX_REGIONS is not defined: build the kernel through CMake (see CMakeLists.txt)"
#endif
constexpr size_t MAX_REGIONS = SEELE_MAX_REGIONS;

// Static hardware description of one enabled CPU from firmware `/cpus`.
// Runtime boot-hart identity is a single scalar (`Info::boot_hartid()`), not a
// per-hart flag.
struct hart_desc {
    uint64_t hartid = 0;
    std::string_view isa;
};

class Info;

// Sorted, non-overlapping physical memory ranges discovered from firmware,
// separated by ownership so consumers never filter on a tag enum.
class MemoryMap {
public:
    constexpr MemoryMap() noexcept = default;

    // Usable RAM banks reported by firmware (before subtracting `reserved()`).
    [[nodiscard]] std::span<const phys_range> usable() const noexcept {
        return m_usable.span();
    }

    // Ranges excluded from the physical page allocator (DTB blob, /memreserve/,
    // all enabled /reserved-memory nodes including `no-map` entries, and
    // initrd).
    [[nodiscard]] std::span<const phys_range> reserved() const noexcept {
        return m_reserved.span();
    }

    // Sorted, non-overlapping subset of `reserved()` marked `no-map` under
    // `/reserved-memory`, which must not be mapped in the kernel direct map.
    [[nodiscard]] std::span<const phys_range> no_map() const noexcept {
        return m_no_map.span();
    }

private:
    friend class Info;
    friend Info& init(Paddr dtb, uint64_t boot_hartid) noexcept;

    PhysRangeSet<MAX_REGIONS> m_usable{};
    PhysRangeSet<MAX_REGIONS> m_reserved{};
    PhysRangeSet<MAX_REGIONS> m_no_map{};
};

// Kernel-lifetime platform topology and enumerated device table populated once
// by `platform::init()`. Non-copyable and non-movable because `DeviceTable`
// entries store back-pointers to the table.
class Info {
public:
    constexpr Info() noexcept = default;
    Info(const Info&) = delete;
    Info& operator= (const Info&) = delete;
    Info(Info&&) = delete;
    Info& operator= (Info&&) = delete;

    [[nodiscard]] const MemoryMap& memory() const noexcept {
        return m_memory;
    }

    [[nodiscard]] std::span<Device> devices() noexcept {
        return m_devices.devices();
    }

    [[nodiscard]] std::span<const Device> devices() const noexcept {
        return m_devices.devices();
    }

    [[nodiscard]] Device* device_by_id(uint32_t id) noexcept {
        return m_devices.device_by_id(id);
    }

    [[nodiscard]] const Device* device_by_id(uint32_t id) const noexcept {
        return m_devices.device_by_id(id);
    }

    [[nodiscard]] std::span<const hart_desc> harts() const noexcept {
        return {m_harts, m_hart_count};
    }

    [[nodiscard]] constexpr uint64_t boot_hartid() const noexcept {
        return m_boot_hartid;
    }

    [[nodiscard]] constexpr uint64_t timebase_frequency() const noexcept {
        return m_timebase_frequency;
    }

    [[nodiscard]] constexpr bool has_sstc() const noexcept {
        return m_has_sstc;
    }

    [[nodiscard]] constexpr std::string_view cmdline() const noexcept {
        return m_cmdline;
    }

private:
    friend Info& init(Paddr dtb, uint64_t boot_hartid) noexcept;

    MemoryMap m_memory{};
    DeviceTable m_devices{};
    hart_desc m_harts[MAX_HARTS]{};
    size_t m_hart_count = 0;

    uint64_t m_boot_hartid = 0;
    uint64_t m_timebase_frequency = 0;
    bool m_has_sstc = false;
    std::string_view m_cmdline;
};

// Initialize the platform layer once on the boot hart, before phymem/vm/drivers:
//   1. Bind the DTB blob into static kernel-lifetime storage and validate it.
//   2. Populate `Info::devices()`, `Info::memory()`, CPU topology, and cmdline.
//
// Returns a mutable reference so `kmain` can hand `devices()` to
// `drivers::probe_all()`; runtime consumers read through `platform::info()`.
[[nodiscard]] Info& init(Paddr dtb, uint64_t boot_hartid) noexcept;

// Read-only view of the discovered platform topology (valid after `init()`).
[[nodiscard]] const Info& info() noexcept;

}  // namespace platform
