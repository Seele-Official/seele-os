#pragma once

// Pure, header-only Sv39 page-table helpers, cursor-based
// recursive range mapping (4 KiB / 2 MiB / 1 GiB leaves), and superpage-aware
// translation.
//
// Unsynchronized and free of kernel allocator/lock dependencies so the same
// code works with both the live kernel page-table allocator and mock table
// pools in KTest. Callers
// inject page-table access and allocation through a policy type `Ops` passed
// as a template parameter satisfying `page_table_reader` / `page_table_ops`:
//   - `static Ops::pa_to_table(Paddr pa)` -> table pointer (const-convertible
//     for readers, mutable for mappers)
//   - `static Ops::table_to_pa(const riscv::PageTable* table)` -> `Paddr`
//   - `static Ops::alloc_table()` -> zeroed `riscv::PageTable*` or `nullptr` on
//     OOM

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "arch/riscv.h"
#include "mm/addr.h"
#include "util/assert.h"

namespace vm::detail {

// Sv39 translation table levels (L0 = 4 KiB, L1 = 2 MiB, L2 = 1 GiB).
enum class PageLevel : uint8_t {
    L0 = 0,
    L1 = 1,
    L2 = 2,
};

// Result of translating a virtual byte address through an Sv39 page table.
struct Translation {
    Paddr pa = null_paddr();
    uint64_t page_size = 0;
    uint64_t perm = 0;

    // Bytes remaining from `pa` to the end of the translated leaf page.
    [[nodiscard]] constexpr uint64_t remaining() const noexcept {
        return page_size - (to_uint64(pa) & (page_size - 1));
    }

    [[nodiscard]] constexpr bool operator== (const Translation&) const noexcept = default;
};

struct map_stats {
    size_t leaf_1g = 0;
    size_t leaf_2m = 0;
    size_t leaf_4k = 0;
    size_t tables_allocated = 0;
};

template <typename Ops>
concept page_table_reader = requires(Paddr pa) {
    { Ops::pa_to_table(pa) } noexcept -> std::convertible_to<const riscv::PageTable*>;
};

template <typename Ops>
concept page_table_ops = requires(Paddr pa, const riscv::PageTable* table) {
    { Ops::pa_to_table(pa) } noexcept -> std::same_as<riscv::PageTable*>;
    { Ops::table_to_pa(table) } noexcept -> std::same_as<Paddr>;
    { Ops::alloc_table() } noexcept -> std::same_as<riscv::PageTable*>;
};

[[nodiscard]] constexpr uint64_t level_page_size(PageLevel level) noexcept {
    return riscv::PGSIZE << (riscv::sv39::VPN_BITS * static_cast<uint8_t>(level));
}

[[nodiscard]] constexpr uint64_t level_offset_mask(PageLevel level) noexcept {
    return level_page_size(level) - 1;
}

template <uint8_t level>
[[nodiscard]] constexpr uint64_t vpn(Vaddr va) noexcept {
    static_assert(level < riscv::sv39::LEVELS, "Sv39 has levels 0, 1, and 2 only");
    constexpr uint64_t shift = riscv::PGSHIFT + (riscv::sv39::VPN_BITS * level);
    return (to_uint64(va) >> shift) & riscv::sv39::VPN_MASK;
}

[[nodiscard]] constexpr uint64_t vpn(Vaddr va, PageLevel level) noexcept {
    const uint64_t shift = riscv::PGSHIFT + (riscv::sv39::VPN_BITS * static_cast<uint8_t>(level));
    return (to_uint64(va) >> shift) & riscv::sv39::VPN_MASK;
}

[[nodiscard]] constexpr bool is_canonical(Vaddr va) noexcept {
    const uint64_t raw = to_uint64(va);
    constexpr uint64_t shift = riscv::sv39::CANONICAL_SHIFT;
    return static_cast<uint64_t>((static_cast<int64_t>(raw << shift)) >> shift) == raw;
}

[[nodiscard]] constexpr bool is_valid(riscv::PageTableEntry pte) noexcept {
    return (pte & riscv::PTE_V) != 0;
}

[[nodiscard]] constexpr bool is_leaf(riscv::PageTableEntry pte) noexcept {
    return is_valid(pte) && (pte & riscv::sv39::PTE_RWX) != 0;
}

[[nodiscard]] constexpr bool is_table(riscv::PageTableEntry pte) noexcept {
    return is_valid(pte) && (pte & riscv::sv39::PTE_RWX) == 0;
}

[[nodiscard]] constexpr bool valid_leaf_perm(uint64_t perm) noexcept {
    if((perm & riscv::sv39::PTE_RWX) == 0) {
        return false;
    }
    if((perm & riscv::PTE_W) != 0 && (perm & riscv::PTE_R) == 0) {
        return false;
    }
    return (perm & ~riscv::PTE_LEAF_MASK) == 0;
}

// Encode a page-aligned physical address into the PPN field of a PTE.
[[nodiscard]] inline riscv::PageTableEntry pa_to_pte(Paddr pa) noexcept {
    SEELE_DASSERT(is_page_aligned(pa), "sv39: pa_to_pte: misaligned {:#x}", pa);
    const uint64_t ppn = to_uint64(pa) >> riscv::PGSHIFT;
    SEELE_DASSERT(ppn <= riscv::PTE_PPN_MASK,
                  "sv39: pa_to_pte: {:#x} exceeds Sv39 physical address width",
                  pa);
    return ppn << riscv::PGFSHIFT;
}

// Recover the base physical address from a PTE, masking reserved upper bits.
[[nodiscard]] constexpr Paddr pte_to_pa(riscv::PageTableEntry pte) noexcept {
    const uint64_t ppn = (pte >> riscv::PGFSHIFT) & riscv::PTE_PPN_MASK;
    return paddr(ppn << riscv::PGSHIFT);
}

namespace impl {

template <page_table_ops Ops>
[[nodiscard]] bool map_level(riscv::PageTable* table,
                             PageLevel level,
                             Vaddr& va,
                             Paddr& pa,
                             uint64_t& remaining,
                             uint64_t perm,
                             PageLevel max_level,
                             map_stats* stats) noexcept {
    const uint64_t entry_size = level_page_size(level);
    const uint64_t entry_mask = entry_size - 1;
    const bool can_leaf = static_cast<uint8_t>(level) <= static_cast<uint8_t>(max_level);

    for(uint64_t idx = vpn(va, level); idx < riscv::sv39::ENTRIES_PER_TABLE && remaining > 0;
        ++idx) {
        riscv::PageTableEntry& pte = (*table)[idx];
        const bool aligned =
            ((to_uint64(va) & entry_mask) == 0) && ((to_uint64(pa) & entry_mask) == 0);
        if(can_leaf && remaining >= entry_size && aligned) {
            SEELE_ASSERT(!is_valid(pte),
                         "sv39: map_range: {:#x} (level {}) is already mapped (pte={:#x})",
                         va,
                         static_cast<unsigned>(level),
                         pte);
            pte = pa_to_pte(pa) | perm | riscv::PTE_V;
            if(stats != nullptr) {
                if(level == PageLevel::L2) {
                    ++stats->leaf_1g;
                } else if(level == PageLevel::L1) {
                    ++stats->leaf_2m;
                } else {
                    ++stats->leaf_4k;
                }
            }
            va += entry_size;
            pa += entry_size;
            remaining -= entry_size;
            continue;
        }

        SEELE_ASSERT(level != PageLevel::L0,
                     "sv39: map_range: unaligned leaf at L0 va={:#x} pa={:#x} rem={:#x}",
                     va,
                     pa,
                     remaining);

        riscv::PageTable* child = nullptr;
        if(is_valid(pte)) {
            SEELE_ASSERT(is_table(pte),
                         "sv39: map_range: superpage conflict at level {} va={:#x} pte={:#x}",
                         static_cast<unsigned>(level),
                         va,
                         pte);
            child = Ops::pa_to_table(pte_to_pa(pte));
        } else {
            child = Ops::alloc_table();
            if(child == nullptr) {
                return false;
            }
            if(stats != nullptr) {
                ++stats->tables_allocated;
            }
            pte = pa_to_pte(Ops::table_to_pa(child)) | riscv::PTE_V;
        }

        const auto next_level = static_cast<PageLevel>(static_cast<uint8_t>(level) - 1);
        if(!map_level<Ops>(child, next_level, va, pa, remaining, perm, max_level, stats)) {
            return false;
        }
    }
    return true;
}

}  // namespace impl

// Cursor-based recursive mapper: maps `[va, va + size)` to `[pa, pa + size)`
// with `perm | PTE_V`, greedily emitting leaves up to `max_level`. Panics on
// misaligned arguments, invalid `perm`, non-canonical ranges, crossing Sv39's
// canonical-half gap, or colliding with an existing mapping/superpage.
//
// Returns `false` only if `Ops::alloc_table()` returns `nullptr`. On OOM, any
// leaf PTEs written and intermediate tables allocated before the failing
// allocation remain linked in `root` (partial modification; callers either
// panic or tear down the page table).
template <page_table_ops Ops>
[[nodiscard]] bool map_range(riscv::PageTable* root,
                             Vaddr va,
                             Paddr pa,
                             uint64_t size,
                             uint64_t perm,
                             PageLevel max_level,
                             map_stats* stats = nullptr) noexcept {
    SEELE_ASSERT(root != nullptr, "sv39: map_range() with null root");
    SEELE_ASSERT(is_page_aligned(va) && is_page_aligned(pa) && is_page_multiple(size),
                 "sv39: map_range: va={:#x} pa={:#x} size={:#x} is not page aligned",
                 va,
                 pa,
                 size);
    SEELE_ASSERT(valid_leaf_perm(perm), "sv39: map_range: invalid leaf permission {:#x}", perm);
    if(size == 0) {
        return true;
    }

    SEELE_ASSERT(range_fits(va, size) && range_fits(pa, size),
                 "sv39: map_range: va={:#x} pa={:#x} size={:#x} overflows",
                 va,
                 pa,
                 size);
    const Vaddr last_va = va + (size - 1);
    SEELE_ASSERT(is_canonical(va) && is_canonical(last_va),
                 "sv39: map_range: [{:#x}, {:#x}) is not canonical Sv39",
                 va,
                 range_end(va, size));
    SEELE_ASSERT(((to_uint64(va) ^ to_uint64(last_va)) & (uint64_t{1} << 63)) == 0,
                 "sv39: map_range: [{:#x}, {:#x}) crosses Sv39 canonical halves",
                 va,
                 range_end(va, size));

    Vaddr cur_va = va;
    Paddr cur_pa = pa;
    uint64_t remaining = size;
    const bool ok = impl::map_level<Ops>(root,
                                         PageLevel::L2,
                                         cur_va,
                                         cur_pa,
                                         remaining,
                                         perm,
                                         max_level,
                                         stats);
    if(ok) {
        SEELE_ASSERT(remaining == 0, "sv39: map_range: internal cursor mismatch");
    }
    return ok;
}

// Translate virtual byte address `va` through `root`, recognizing 1 GiB (L2),
// 2 MiB (L1), and 4 KiB (L0) leaves. Requires `PTE_U == require_user` and all
// bits of `required_perm`. Returns `std::nullopt` for non-canonical, unmapped,
// or permission-mismatched addresses.
template <page_table_reader Ops>
[[nodiscard]] std::optional<Translation> translate(const riscv::PageTable* root,
                                                   Vaddr va,
                                                   uint64_t required_perm,
                                                   bool require_user) noexcept {
    SEELE_ASSERT(root != nullptr, "sv39: translate() with null root");
    if(!is_canonical(va)) {
        return std::nullopt;
    }

    const riscv::PageTable* table = root;
    for(int lvl = static_cast<int>(riscv::sv39::LEVELS) - 1; lvl >= 0; --lvl) {
        const auto level = static_cast<PageLevel>(lvl);
        const riscv::PageTableEntry pte = (*table)[vpn(va, level)];
        if(!is_valid(pte)) {
            return std::nullopt;
        }
        if(is_leaf(pte)) {
            const bool is_user = (pte & riscv::PTE_U) != 0;
            if(is_user != require_user || (pte & required_perm) != required_perm) {
                return std::nullopt;
            }
            const uint64_t page_size = level_page_size(level);
            const uint64_t mask = page_size - 1;
            const Paddr base_pa = pte_to_pa(pte);
            SEELE_ASSERT((to_uint64(base_pa) & mask) == 0,
                         "sv39: translate: misaligned level-{} leaf PPN {:#x} (pte={:#x})",
                         lvl,
                         base_pa,
                         pte);
            return Translation{
                .pa = base_pa + (to_uint64(va) & mask),
                .page_size = page_size,
                .perm = pte & riscv::PTE_LEAF_MASK,
            };
        }
        SEELE_ASSERT(lvl > 0, "sv39: translate: reserved non-leaf PTE at L0 ({:#x})", pte);
        table = Ops::pa_to_table(pte_to_pa(pte));
    }
    return std::nullopt;
}

}  // namespace vm::detail
