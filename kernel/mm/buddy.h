#pragma once

// Pure, host-testable buddy allocator core for one physical RAM zone
// (single `is_free` bitmap; callers supply explicit block order on free).
//
// Each zone indexes blocks in a coordinate frame aligned outward to
// `MAX_ORDER_PAGES` (2^MAX_ORDER pages). Pages in the padding outside
// `[first_pfn, last_pfn)` remain permanently zero in the bitmap, so buddy
// lookups (`idx ^ 1`) never leave the bitmap array and never coalesce across
// zone boundaries or reserved holes.
//
// Invariant:
//   - `is_free(order, idx) == 1` iff block `(order, idx)` is currently linked
//     into `m_free_lists[order]`.
//
// Unsynchronized: callers provide external locking. Trivially destructible so
// static kernel arrays emit no `__cxa_atexit` registration.

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include "arch/riscv.h"
#include "mm/addr.h"
#include "util/list.h"

namespace phymem::detail {

// Orders 0..MAX_ORDER cover 4 KiB up to 4 MiB (Sv39 2 MiB superpage is order 9).
constexpr size_t MAX_ORDER = 10;
constexpr size_t ORDER_COUNT = MAX_ORDER + 1;
constexpr uint64_t MAX_ORDER_PAGES = uint64_t{1} << MAX_ORDER;
static_assert(ORDER_COUNT <= 32, "BuddyZone::m_free_mask is a 32-bit bitmask");

[[nodiscard]] constexpr uint64_t order_pages(size_t order) noexcept {
    return uint64_t{1} << order;
}

[[nodiscard]] constexpr uint64_t order_size(size_t order) noexcept {
    return riscv::PGSIZE << order;
}

class BuddyZone {
public:
    constexpr BuddyZone() noexcept = default;
    ~BuddyZone() noexcept = default;

    BuddyZone(const BuddyZone&) = delete;
    BuddyZone& operator= (const BuddyZone&) = delete;
    BuddyZone(BuddyZone&&) = delete;
    BuddyZone& operator= (BuddyZone&&) = delete;

    // Return the number of `uint64_t` bitmap words required to cover the
    // half-open PFN range `[first_pfn, last_pfn)`.
    [[nodiscard]] static constexpr size_t bitmap_words(uint64_t first_pfn,
                                                       uint64_t last_pfn) noexcept {
        if(first_pfn >= last_pfn || last_pfn > UINT64_MAX - MAX_ORDER_PAGES) {
            return 0;
        }
        const uint64_t aligned_start = align_down_max(first_pfn);
        const uint64_t aligned_end = align_up_max(last_pfn);
        const uint64_t total_slots = aligned_end - aligned_start;

        size_t total_bits = 0;
        for(size_t order = 0; order <= MAX_ORDER; ++order) {
            total_bits += static_cast<size_t>(total_slots >> order);
        }
        return total_bits / 64 + (total_bits % 64 != 0 ? 1 : 0);
    }

    // Return the exact bitmap size in bytes (a multiple of `sizeof(uint64_t)`).
    [[nodiscard]] static constexpr size_t bitmap_bytes(uint64_t first_pfn,
                                                       uint64_t last_pfn) noexcept {
        return bitmap_words(first_pfn, last_pfn) * sizeof(uint64_t);
    }

    // Initialize an empty zone covering `[first_pfn, last_pfn)`. `mem_base`
    // must point to the mapped storage of `first_pfn` (aligned to
    // `alignof(FreeNode)`, i.e. `alignof(void*)`), and `bitmap` must hold at
    // least `bitmap_words(first_pfn, last_pfn)` words.
    //
    // After init(), every page in the zone is treated as unavailable/allocated
    // (bitmap zeroed). Call `add_free_range()` for usable free spans.
    void init(uint64_t first_pfn,
              uint64_t last_pfn,
              std::byte* mem_base,
              std::span<uint64_t> bitmap) noexcept;

    // Decompose `[lo_pfn, hi_pfn)` into maximal aligned buddy blocks and
    // insert them into the free lists (coalescing with any already-free
    // buddies). Panics if out of zone bounds or overlapping an already-free
    // block.
    void add_free_range(uint64_t lo_pfn, uint64_t hi_pfn) noexcept;

    // Allocate a contiguous block of `2^order` pages aligned to
    // `order_size(order)`. Returns `null_paddr()` when no block of at least
    // `order` is available. Panics if `order > MAX_ORDER`.
    [[nodiscard]] Paddr alloc(size_t order = 0) noexcept;

    // Return a previously allocated block of `2^order` pages to the zone and
    // coalesce with free buddies. Checks alignment, zone bounds, and both
    // direct and ancestor `is_free` bits in every build; Debug/host builds
    // also verify that no descendant block (orders `0..order-1`) is already
    // marked free. Panics on invalid order, misaligned or interior addresses,
    // out-of-zone addresses, double-free, or wrong-order free.
    void free(Paddr page, size_t order = 0) noexcept;

    [[nodiscard]] bool contains(Paddr page) const noexcept {
        const uint64_t pfn = to_uint64(page) >> riscv::PGSHIFT;
        return pfn >= m_first_pfn && pfn < m_last_pfn;
    }

    [[nodiscard]] Paddr first() const noexcept {
        return paddr(m_first_pfn << riscv::PGSHIFT);
    }

    [[nodiscard]] Paddr last() const noexcept {
        return paddr(m_last_pfn << riscv::PGSHIFT);
    }

    [[nodiscard]] size_t free_pages() const noexcept {
        return m_free_pages;
    }

    [[nodiscard]] size_t free_blocks(size_t order) const noexcept;

private:
    struct FreeNode {
        IntrusiveLink<FreeNode> node{};
    };

    static_assert(sizeof(FreeNode) <= riscv::PGSIZE, "FreeNode must fit in a single page");
    static_assert(riscv::PGSIZE % alignof(FreeNode) == 0,
                  "every page must satisfy FreeNode alignment");

    [[nodiscard]] static constexpr uint64_t align_down_max(uint64_t pfn) noexcept {
        return pfn & ~(MAX_ORDER_PAGES - 1);
    }

    [[nodiscard]] static constexpr uint64_t align_up_max(uint64_t pfn) noexcept {
        return (pfn + MAX_ORDER_PAGES - 1) & ~(MAX_ORDER_PAGES - 1);
    }

    [[nodiscard]] bool test_bit(size_t bit_index) const noexcept;
    void set_bit(size_t bit_index) noexcept;
    void clear_bit(size_t bit_index) noexcept;

    [[nodiscard]] bool is_free(size_t order, uint64_t idx) const noexcept;
    void set_free(size_t order, uint64_t idx) noexcept;
    void clear_free(size_t order, uint64_t idx) noexcept;

    [[nodiscard]] std::byte* raw_page_ptr(uint64_t pfn) const noexcept;
    [[nodiscard]] FreeNode* node_at(uint64_t pfn) const noexcept;
    [[nodiscard]] uint64_t pfn_of(const FreeNode* node) const noexcept;

    void push_free_block(size_t order, uint64_t pfn) noexcept;
    [[nodiscard]] uint64_t pop_free_block(size_t order) noexcept;
    void erase_free_block(size_t order, uint64_t pfn) noexcept;

    void coalesce_and_insert(uint64_t pfn, size_t order) noexcept;

    uint64_t m_first_pfn = 0;
    uint64_t m_last_pfn = 0;
    uint64_t m_aligned_start_pfn = 0;
    uint64_t m_total_slots = 0;

    std::byte* m_mem_base = nullptr;
    uint64_t* m_bitmap = nullptr;

    size_t m_free_bit_offset[ORDER_COUNT]{};

    IntrusiveList<FreeNode> m_free_lists[ORDER_COUNT]{};
    uint32_t m_free_mask = 0;
    size_t m_free_pages = 0;
};

static_assert(std::is_trivially_destructible_v<BuddyZone>,
              "BuddyZone must be trivially destructible for static kernel storage");

}  // namespace phymem::detail
