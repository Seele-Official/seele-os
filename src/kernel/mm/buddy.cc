#include "mm/buddy.h"

#include <cstddef>
#include <cstdint>
#include <new>

#include "util/assert.h"

namespace phymem::detail {

void BuddyZone::init(uint64_t first_pfn,
                     uint64_t last_pfn,
                     std::byte* mem_base,
                     std::span<uint64_t> bitmap) noexcept {
    SEELE_ASSERT(first_pfn < last_pfn,
                 "buddy: invalid PFN range [{:#x}, {:#x})",
                 first_pfn,
                 last_pfn);
    SEELE_ASSERT(last_pfn <= UINT64_MAX - MAX_ORDER_PAGES,
                 "buddy: PFN range end {:#x} too close to UINT64_MAX",
                 last_pfn);
    SEELE_ASSERT(mem_base != nullptr, "buddy: null memory base");
    SEELE_ASSERT(reinterpret_cast<uintptr_t>(mem_base) % alignof(FreeNode) == 0,
                 "buddy: mem_base is not aligned to FreeNode");

    const size_t required_words = bitmap_words(first_pfn, last_pfn);
    SEELE_ASSERT(bitmap.size() >= required_words,
                 "buddy: bitmap too small (got {} words, need {})",
                 bitmap.size(),
                 required_words);

    m_first_pfn = first_pfn;
    m_last_pfn = last_pfn;
    m_aligned_start_pfn = align_down_max(first_pfn);
    m_total_slots = align_up_max(last_pfn) - m_aligned_start_pfn;
    m_mem_base = mem_base;
    m_bitmap = bitmap.data();

    m_free_bit_offset[0] = 0;
    for(size_t order = 1; order <= MAX_ORDER; ++order) {
        m_free_bit_offset[order] =
            m_free_bit_offset[order - 1] + static_cast<size_t>(m_total_slots >> (order - 1));
    }

    for(size_t i = 0; i < required_words; ++i) {
        m_bitmap[i] = 0;
    }

    for(IntrusiveList<FreeNode>& list: m_free_lists) {
        list.clear();
    }
    m_free_mask = 0;
    m_free_pages = 0;
}

void BuddyZone::add_free_range(uint64_t lo_pfn, uint64_t hi_pfn) noexcept {
    SEELE_ASSERT(m_bitmap != nullptr, "buddy: zone not initialized");
    SEELE_ASSERT(m_first_pfn <= lo_pfn && lo_pfn <= hi_pfn && hi_pfn <= m_last_pfn,
                 "buddy: free range [{:#x}, {:#x}) outside zone [{:#x}, {:#x})",
                 lo_pfn,
                 hi_pfn,
                 m_first_pfn,
                 m_last_pfn);

    uint64_t cur = lo_pfn;
    while(cur < hi_pfn) {
        // Avoid libgcc __ctzdi2/__clzdi2 helpers on rv64gc targets without Zbb.
        size_t align_order = 0;
        while(align_order < MAX_ORDER && ((cur >> align_order) & 1u) == 0) {
            ++align_order;
        }
        const uint64_t remaining = hi_pfn - cur;
        size_t size_order = 0;
        while(size_order < MAX_ORDER && order_pages(size_order + 1) <= remaining) {
            ++size_order;
        }
        const size_t order = align_order < size_order ? align_order : size_order;

        const uint64_t rel_pfn = cur - m_aligned_start_pfn;
        for(size_t k = order; k <= MAX_ORDER; ++k) {
            SEELE_ASSERT(!is_free(k, rel_pfn >> k),
                         "buddy: add_free_range overlaps free block at pfn {:#x} order {}",
                         cur,
                         k);
        }

        m_free_pages += static_cast<size_t>(order_pages(order));
        coalesce_and_insert(cur, order);
        cur += order_pages(order);
    }
}

Paddr BuddyZone::alloc(size_t order) noexcept {
    SEELE_ASSERT(order <= MAX_ORDER,
                 "buddy: alloc order {} exceeds MAX_ORDER {}",
                 order,
                 MAX_ORDER);

    size_t cur_order = order;
    while(cur_order <= MAX_ORDER && (m_free_mask & (uint32_t{1} << cur_order)) == 0) {
        ++cur_order;
    }
    if(cur_order > MAX_ORDER) {
        return null_paddr();
    }
    const uint64_t pfn = pop_free_block(cur_order);
    const uint64_t rel_pfn = pfn - m_aligned_start_pfn;

    SEELE_ASSERT(is_free(cur_order, rel_pfn >> cur_order),
                 "buddy: popped block at pfn {:#x} order {} was not marked free",
                 pfn,
                 cur_order);
    clear_free(cur_order, rel_pfn >> cur_order);

    while(cur_order > order) {
        --cur_order;

        const uint64_t right_pfn = pfn + order_pages(cur_order);
        const uint64_t right_idx = (right_pfn - m_aligned_start_pfn) >> cur_order;
        SEELE_ASSERT(!is_free(cur_order, right_idx),
                     "buddy: split right half already marked free at pfn {:#x} order {}",
                     right_pfn,
                     cur_order);
        set_free(cur_order, right_idx);
        push_free_block(cur_order, right_pfn);
    }

    m_free_pages -= static_cast<size_t>(order_pages(order));
    return paddr(pfn << riscv::PGSHIFT);
}

void BuddyZone::free(Paddr page, size_t order) noexcept {
    SEELE_ASSERT(order <= MAX_ORDER, "buddy: free order {} exceeds MAX_ORDER {}", order, MAX_ORDER);
    SEELE_ASSERT(is_page_aligned(page), "buddy: free misaligned address {:#x}", page);
    SEELE_ASSERT(contains(page),
                 "buddy: free {:#x} outside zone [{:#x}, {:#x})",
                 page,
                 first(),
                 last());

    const uint64_t pfn = to_uint64(page) >> riscv::PGSHIFT;
    const uint64_t pages = order_pages(order);
    SEELE_ASSERT(pfn + pages <= m_last_pfn,
                 "buddy: free block [{:#x}, +{:#x} pages) exceeds zone end {:#x}",
                 page,
                 pages,
                 last());
    SEELE_ASSERT((pfn & (pages - 1)) == 0,
                 "buddy: free misaligned/interior page {:#x} for order {}",
                 page,
                 order);

    const uint64_t rel_pfn = pfn - m_aligned_start_pfn;
    SEELE_ASSERT(!is_free(order, rel_pfn >> order),
                 "buddy: double free of {:#x} (order {})",
                 page,
                 order);
    for(size_t k = order + 1; k <= MAX_ORDER; ++k) {
        SEELE_ASSERT(!is_free(k, rel_pfn >> k),
                     "buddy: double free of {:#x} (order {}) inside free order-{} block",
                     page,
                     order,
                     k);
    }
#ifndef NDEBUG
    for(size_t k = 0; k < order; ++k) {
        const uint64_t sub_begin = rel_pfn >> k;
        const uint64_t sub_count = uint64_t{1} << (order - k);
        for(uint64_t i = 0; i < sub_count; ++i) {
            SEELE_DASSERT(
                !is_free(k, sub_begin + i),
                "buddy: wrong-order free of {:#x} (order {}) contains free order-{} " "sub-block",
                page,
                order,
                k);
        }
    }
#endif

    m_free_pages += static_cast<size_t>(pages);
    coalesce_and_insert(pfn, order);
}

size_t BuddyZone::free_blocks(size_t order) const noexcept {
    SEELE_ASSERT(order <= MAX_ORDER,
                 "buddy: free_blocks order {} exceeds MAX_ORDER {}",
                 order,
                 MAX_ORDER);
    return m_free_lists[order].size();
}

bool BuddyZone::test_bit(size_t bit_index) const noexcept {
    return (m_bitmap[bit_index / 64] & (uint64_t{1} << (bit_index % 64))) != 0;
}

void BuddyZone::set_bit(size_t bit_index) noexcept {
    m_bitmap[bit_index / 64] |= uint64_t{1} << (bit_index % 64);
}

void BuddyZone::clear_bit(size_t bit_index) noexcept {
    m_bitmap[bit_index / 64] &= ~(uint64_t{1} << (bit_index % 64));
}

bool BuddyZone::is_free(size_t order, uint64_t idx) const noexcept {
    return test_bit(m_free_bit_offset[order] + static_cast<size_t>(idx));
}

void BuddyZone::set_free(size_t order, uint64_t idx) noexcept {
    set_bit(m_free_bit_offset[order] + static_cast<size_t>(idx));
}

void BuddyZone::clear_free(size_t order, uint64_t idx) noexcept {
    clear_bit(m_free_bit_offset[order] + static_cast<size_t>(idx));
}

std::byte* BuddyZone::raw_page_ptr(uint64_t pfn) const noexcept {
    return m_mem_base + ((pfn - m_first_pfn) << riscv::PGSHIFT);
}

BuddyZone::FreeNode* BuddyZone::node_at(uint64_t pfn) const noexcept {
    return std::launder(reinterpret_cast<FreeNode*>(raw_page_ptr(pfn)));
}

uint64_t BuddyZone::pfn_of(const FreeNode* node) const noexcept {
    const uintptr_t diff =
        reinterpret_cast<uintptr_t>(node) - reinterpret_cast<uintptr_t>(m_mem_base);
    return m_first_pfn + (diff >> riscv::PGSHIFT);
}

void BuddyZone::push_free_block(size_t order, uint64_t pfn) noexcept {
    // Begin a fresh FreeNode lifetime so IntrusiveList sees null links
    // regardless of what the caller previously stored in the page.
    FreeNode* node = new (raw_page_ptr(pfn)) FreeNode{};
    m_free_lists[order].push_front(node);
    m_free_mask |= uint32_t{1} << order;
}

uint64_t BuddyZone::pop_free_block(size_t order) noexcept {
    FreeNode* node = m_free_lists[order].pop_front();
    SEELE_ASSERT(node != nullptr, "buddy: free_mask out of sync with free list {}", order);
    if(m_free_lists[order].empty()) {
        m_free_mask &= ~(uint32_t{1} << order);
    }
    return pfn_of(node);
}

void BuddyZone::erase_free_block(size_t order, uint64_t pfn) noexcept {
    m_free_lists[order].erase(node_at(pfn));
    if(m_free_lists[order].empty()) {
        m_free_mask &= ~(uint32_t{1} << order);
    }
}

void BuddyZone::coalesce_and_insert(uint64_t pfn, size_t order) noexcept {
    uint64_t cur_pfn = pfn;
    size_t cur_order = order;

    while(cur_order < MAX_ORDER) {
        const uint64_t idx = (cur_pfn - m_aligned_start_pfn) >> cur_order;
        const uint64_t buddy_idx = idx ^ 1;
        if(!is_free(cur_order, buddy_idx)) {
            break;
        }

        const uint64_t buddy_pfn = cur_pfn ^ order_pages(cur_order);
        clear_free(cur_order, buddy_idx);
        erase_free_block(cur_order, buddy_pfn);

        cur_pfn &= ~order_pages(cur_order);
        ++cur_order;
    }

    const uint64_t final_idx = (cur_pfn - m_aligned_start_pfn) >> cur_order;
    set_free(cur_order, final_idx);
    push_free_block(cur_order, cur_pfn);
}

}  // namespace phymem::detail
