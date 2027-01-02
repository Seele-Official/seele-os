#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <string.h>

#include "arch/riscv.h"
#include "mm/addr.h"
#include "mm/buddy.h"
#include "test/ktest.h"

namespace {

using namespace phymem::detail;

constexpr size_t SCRATCH_PAGES = 2560;
constexpr size_t BITMAP_WORDS = 256;
constexpr size_t MAX_LIVE_BLOCKS = 2048;

struct live_block {
    Paddr pa;
    size_t order;
    uint8_t pattern;
};

// Static .bss scratch buffers so buddy tests stay well within kernel stack and
// allocator limits (zero bytes added to the on-disk kernel image).
alignas(riscv::PGSIZE) std::byte g_buddy_scratch[SCRATCH_PAGES * riscv::PGSIZE];
uint64_t g_bitmap_scratch[BITMAP_WORDS];
Paddr g_alloc_scratch[SCRATCH_PAGES];
live_block g_live_scratch[MAX_LIVE_BLOCKS];

struct BlockSnapshot {
    size_t counts[ORDER_COUNT]{};

    [[nodiscard]] bool operator== (const BlockSnapshot&) const noexcept = default;
};

struct TestZone {
    BuddyZone zone{};
    std::byte* mem_base = nullptr;

    void init(uint64_t first_pfn,
              uint64_t last_pfn,
              size_t page_offset = 0,
              size_t word_offset = 0) noexcept {
        const size_t pages = static_cast<size_t>(last_pfn - first_pfn);
        const size_t words = BuddyZone::bitmap_words(first_pfn, last_pfn);
        KTEST_ASSERT_LE(page_offset + pages, SCRATCH_PAGES);
        KTEST_ASSERT_LE(word_offset + words, BITMAP_WORDS);

        this->mem_base = g_buddy_scratch + page_offset * riscv::PGSIZE;
        uint64_t* bitmap_ptr = g_bitmap_scratch + word_offset;

        // Pre-fill with a non-zero pattern to verify init() clears all bits.
        for(size_t i = 0; i < words; ++i) {
            bitmap_ptr[i] = 0xdead'beef'cafe'babeull;
        }
        this->zone.init(first_pfn,
                        last_pfn,
                        this->mem_base,
                        std::span<uint64_t>{bitmap_ptr, words});
    }

    [[nodiscard]] std::byte* page_ptr(Paddr pa) const noexcept {
        const uint64_t pfn = to_uint64(pa) >> riscv::PGSHIFT;
        const uint64_t first_pfn = to_uint64(this->zone.first()) >> riscv::PGSHIFT;
        return this->mem_base + static_cast<size_t>(pfn - first_pfn) * riscv::PGSIZE;
    }

    [[nodiscard]] BlockSnapshot snapshot_blocks() const noexcept {
        BlockSnapshot snap{};
        for(size_t o = 0; o <= MAX_ORDER; ++o) {
            snap.counts[o] = this->zone.free_blocks(o);
        }
        return snap;
    }
};

void expect_blocks_eq(const BlockSnapshot& actual, const BlockSnapshot& expected) noexcept {
    for(size_t o = 0; o <= MAX_ORDER; ++o) {
        KTEST_EXPECT_EQ(actual.counts[o], expected.counts[o], "order={}", o);
    }
}

uint64_t xorshift64(uint64_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

struct[[= ktest::suite{"buddy"}]] BuddySuite {
    [[= ktest::test]] static void bitmap_sizing_and_alignment() {
        constexpr uint64_t M = MAX_ORDER_PAGES;

        // Empty / invalid / overflowing ranges report 0 words.
        KTEST_EXPECT_EQ(BuddyZone::bitmap_words(100, 100), 0);
        KTEST_EXPECT_EQ(BuddyZone::bitmap_words(200, 100), 0);
        KTEST_EXPECT_EQ(BuddyZone::bitmap_words(100, UINT64_MAX), 0);

        // Exact 1 * MAX_ORDER_PAGES frame: is_free has 2M - 1 bits.
        const size_t expected_one_frame_bits = 2 * static_cast<size_t>(M) - 1;
        const size_t expected_one_frame_words = (expected_one_frame_bits + 63) / 64;
        KTEST_EXPECT_EQ(BuddyZone::bitmap_words(0, M), expected_one_frame_words);
        KTEST_EXPECT_EQ(BuddyZone::bitmap_bytes(0, M), expected_one_frame_words * sizeof(uint64_t));

        // A single page rounds outward to one MAX_ORDER_PAGES coordinate frame.
        KTEST_EXPECT_EQ(BuddyZone::bitmap_words(5, 6), expected_one_frame_words);
        KTEST_EXPECT_EQ(BuddyZone::bitmap_words(0x80003, 0x80004), expected_one_frame_words);

        // Crossing a MAX_ORDER_PAGES boundary spans two coordinate frames.
        const size_t expected_two_frame_bits = 2 * expected_one_frame_bits;
        const size_t expected_two_frame_words = (expected_two_frame_bits + 63) / 64;
        KTEST_EXPECT_EQ(BuddyZone::bitmap_words(M - 1, M + 1), expected_two_frame_words);
        KTEST_EXPECT_EQ(BuddyZone::bitmap_words(0, 2 * M), expected_two_frame_words);
    }

    [[= ktest::test]] static void split_and_coalesce_all_orders() {
        constexpr uint64_t BASE_PFN = 0x80000;
        constexpr uint64_t PAGES = 2 * MAX_ORDER_PAGES;
        TestZone tz{};
        tz.init(BASE_PFN, BASE_PFN + PAGES);
        tz.zone.add_free_range(BASE_PFN, BASE_PFN + PAGES);

        const BlockSnapshot initial = tz.snapshot_blocks();
        KTEST_EXPECT_EQ(tz.zone.free_pages(), PAGES);
        KTEST_EXPECT_EQ(tz.zone.free_blocks(MAX_ORDER), 2);

        for(size_t order = 0; order <= MAX_ORDER; ++order) {
            KTEST_SCOPED_TRACE("order={}", order);
            const Paddr pa = tz.zone.alloc(order);
            KTEST_ASSERT(!is_null(pa));
            KTEST_EXPECT_EQ(to_uint64(pa) & (order_size(order) - 1), 0);
            KTEST_EXPECT_EQ(tz.zone.free_pages(), PAGES - order_pages(order));

            // Splitting one MAX_ORDER block leaves exactly one buddy at each order
            // from `order` up to MAX_ORDER - 1, plus the untouched second root block.
            for(size_t k = 0; k < order; ++k) {
                KTEST_EXPECT_EQ(tz.zone.free_blocks(k), 0);
            }
            for(size_t k = order; k < MAX_ORDER; ++k) {
                KTEST_EXPECT_EQ(tz.zone.free_blocks(k), 1);
            }
            KTEST_EXPECT_EQ(tz.zone.free_blocks(MAX_ORDER), 1);

            tz.zone.free(pa, order);
            KTEST_EXPECT_EQ(tz.zone.free_pages(), PAGES);
            expect_blocks_eq(tz.snapshot_blocks(), initial);
        }

        // Exhausting MAX_ORDER returns null_paddr() on the third request.
        const Paddr b0 = tz.zone.alloc(MAX_ORDER);
        const Paddr b1 = tz.zone.alloc(MAX_ORDER);
        const Paddr b2 = tz.zone.alloc(MAX_ORDER);
        KTEST_EXPECT(!is_null(b0));
        KTEST_EXPECT(!is_null(b1));
        KTEST_EXPECT(is_null(b2));
        KTEST_EXPECT_EQ(tz.zone.free_pages(), 0);

        tz.zone.free(b1, MAX_ORDER);
        tz.zone.free(b0, MAX_ORDER);
        expect_blocks_eq(tz.snapshot_blocks(), initial);
    }

    [[= ktest::test]] static void unaligned_bank_boundaries_and_ghost_pages() {
        constexpr uint64_t FIRST_PFN = 0x80003;
        constexpr uint64_t LAST_PFN = 0x80000 + 2500;
        constexpr size_t TOTAL_PAGES = static_cast<size_t>(LAST_PFN - FIRST_PFN);

        TestZone tz{};
        tz.init(FIRST_PFN, LAST_PFN);
        tz.zone.add_free_range(FIRST_PFN, LAST_PFN);

        const BlockSnapshot initial = tz.snapshot_blocks();
        KTEST_EXPECT_EQ(tz.zone.free_pages(), TOTAL_PAGES);

        size_t alloc_count = 0;
        for(size_t i = 0; i < TOTAL_PAGES; ++i) {
            const Paddr pa = tz.zone.alloc(0);
            KTEST_ASSERT(!is_null(pa));
            KTEST_ASSERT(tz.zone.contains(pa));
            const uint64_t pfn = to_uint64(pa) >> riscv::PGSHIFT;
            KTEST_EXPECT_GE(pfn, FIRST_PFN);
            KTEST_EXPECT_LT(pfn, LAST_PFN);

            const uint64_t tag = 0xa5a5'0000'0000'0000ull | pfn;
            std::byte* ptr = tz.page_ptr(pa);
            memcpy(ptr, &tag, sizeof(tag));
            memcpy(ptr + riscv::PGSIZE - sizeof(tag), &tag, sizeof(tag));
            g_alloc_scratch[alloc_count++] = pa;
        }

        KTEST_EXPECT(is_null(tz.zone.alloc(0)));
        KTEST_EXPECT_EQ(tz.zone.free_pages(), 0);

        // Verify no page overwrote another.
        for(size_t i = 0; i < alloc_count; ++i) {
            const Paddr pa = g_alloc_scratch[i];
            const uint64_t pfn = to_uint64(pa) >> riscv::PGSHIFT;
            const uint64_t expected = 0xa5a5'0000'0000'0000ull | pfn;
            uint64_t head = 0;
            uint64_t tail = 0;
            const std::byte* ptr = tz.page_ptr(pa);
            memcpy(&head, ptr, sizeof(head));
            memcpy(&tail, ptr + riscv::PGSIZE - sizeof(tail), sizeof(tail));
            KTEST_EXPECT_EQ(head, expected);
            KTEST_EXPECT_EQ(tail, expected);
        }

        // Free in scrambled order and verify full coalescing back to initial state.
        uint64_t rng = 0x1234'5678'9abc'def0ull;
        for(size_t i = alloc_count; i > 1; --i) {
            const size_t j = static_cast<size_t>(xorshift64(rng) % i);
            std::swap(g_alloc_scratch[i - 1], g_alloc_scratch[j]);
        }
        for(size_t i = 0; i < alloc_count; ++i) {
            tz.zone.free(g_alloc_scratch[i]);
        }

        KTEST_EXPECT_EQ(tz.zone.free_pages(), TOTAL_PAGES);
        expect_blocks_eq(tz.snapshot_blocks(), initial);
    }

    [[= ktest::test]] static void holes_and_deferred_boot_stack_coalescing() {
        // Layout inside [0x80000, 0x80400) (1024 pages = 1 MAX_ORDER block):
        //   [0x80000, 0x80010): simulated kernel image (permanent hole)
        //   [0x80010, 0x80024): simulated boot stacks (20 pages, unaligned end)
        //   [0x80024, 0x80200): free
        //   [0x80200, 0x80205): simulated reserved/DTB hole (permanent)
        //   [0x80205, 0x80400): free
        constexpr uint64_t FIRST = 0x80000;
        constexpr uint64_t LAST = 0x80400;
        constexpr uint64_t STACK_LO = 0x80010;
        constexpr uint64_t STACK_HI = 0x80024;
        constexpr size_t STACK_PAGES = static_cast<size_t>(STACK_HI - STACK_LO);

        TestZone tz{};
        tz.init(FIRST, LAST, 0, 0);
        tz.zone.add_free_range(STACK_HI, 0x80200);
        tz.zone.add_free_range(0x80205, LAST);

        const size_t initial_free = (0x80200 - STACK_HI) + (LAST - 0x80205);
        KTEST_EXPECT_EQ(tz.zone.free_pages(), initial_free);

        // Free boot stack pages out of order using single-argument free(Paddr).
        uint64_t stack_pfns[STACK_PAGES]{};
        for(size_t i = 0; i < STACK_PAGES; ++i) {
            stack_pfns[i] = STACK_LO + i;
        }
        uint64_t rng = 0xcafe'babe'0123'4567ull;
        for(size_t i = STACK_PAGES; i > 1; --i) {
            const size_t j = static_cast<size_t>(xorshift64(rng) % i);
            std::swap(stack_pfns[i - 1], stack_pfns[j]);
        }
        for(size_t i = 0; i < STACK_PAGES; ++i) {
            tz.zone.free(paddr(stack_pfns[i] << riscv::PGSHIFT));
        }

        KTEST_EXPECT_EQ(tz.zone.free_pages(), initial_free + STACK_PAGES);

        // Rebuilding an identical reference zone in a disjoint scratch slice checks
        // exact canonical coalescing across the freed boot stack span.
        TestZone ref{};
        ref.init(FIRST, LAST, 1024, 64);
        ref.zone.add_free_range(STACK_LO, 0x80200);
        ref.zone.add_free_range(0x80205, LAST);
        expect_blocks_eq(tz.snapshot_blocks(), ref.snapshot_blocks());
    }

    [[= ktest::test]] static void explicit_order_free_and_coalescing() {
        constexpr uint64_t FIRST = 0x90000;
        constexpr uint64_t LAST = 0x90400;
        TestZone tz{};
        tz.init(FIRST, LAST);
        tz.zone.add_free_range(FIRST, LAST);
        const BlockSnapshot initial = tz.snapshot_blocks();

        struct held_block {
            Paddr pa;
            size_t order;
        };

        constexpr size_t ORDERS[] = {0, 0, 1, 2, 3, 4};
        constexpr size_t HOLD_COUNT = sizeof(ORDERS) / sizeof(ORDERS[0]);
        held_block holds[HOLD_COUNT]{};

        for(size_t i = 0; i < HOLD_COUNT; ++i) {
            const size_t o = ORDERS[i];
            const Paddr pa = tz.zone.alloc(o);
            KTEST_ASSERT(!is_null(pa));
            KTEST_EXPECT_EQ(to_uint64(pa) & (order_size(o) - 1), 0);
            holds[i] = {pa, o};
        }

        for(size_t i = 0; i < HOLD_COUNT; ++i) {
            tz.zone.free(holds[i].pa, holds[i].order);
        }

        expect_blocks_eq(tz.snapshot_blocks(), initial);
    }

    [[= ktest::test]] static void death_checks() {
        constexpr uint64_t FIRST = 0x80000;
        constexpr uint64_t LAST = 0x80400;

        // Double-free at order 0 (hold buddy so the first free stays at order 0).
        {
            TestZone tz{};
            tz.init(FIRST, LAST);
            tz.zone.add_free_range(FIRST, LAST);
            const Paddr pa = tz.zone.alloc(0);
            const Paddr buddy = tz.zone.alloc(0);
            (void)buddy;
            tz.zone.free(pa, 0);
            KTEST_EXPECT_PANIC(tz.zone.free(pa, 0), "double free");
        }

        // Double-free at order 3 (hold buddy so the first free stays at order 3).
        {
            TestZone tz{};
            tz.init(FIRST, LAST);
            tz.zone.add_free_range(FIRST, LAST);
            const Paddr pa = tz.zone.alloc(3);
            const Paddr buddy = tz.zone.alloc(3);
            (void)buddy;
            tz.zone.free(pa, 3);
            KTEST_EXPECT_PANIC(tz.zone.free(pa, 3), "double free");
        }

        // Double-free after coalescing back to MAX_ORDER (ancestor is_free check).
        {
            TestZone tz{};
            tz.init(FIRST, LAST);
            tz.zone.add_free_range(FIRST, LAST);
            const Paddr pa = tz.zone.alloc(3);
            tz.zone.free(pa, 3);
            KTEST_EXPECT_PANIC(tz.zone.free(pa, 3), "double free");
        }

        // Double-free of an order-0 page inside a coalesced larger free block.
        {
            TestZone tz{};
            tz.init(FIRST, LAST);
            tz.zone.add_free_range(FIRST, LAST);
            const Paddr pa = tz.zone.alloc(3);
            tz.zone.free(pa, 3);
            KTEST_EXPECT_PANIC(tz.zone.free(pa + riscv::PGSIZE, 0), "double free");
        }

        // Misaligned / interior page for order > 0.
        {
            TestZone tz{};
            tz.init(FIRST, LAST);
            tz.zone.add_free_range(FIRST, LAST);
            const Paddr pa = tz.zone.alloc(3);
            KTEST_EXPECT_PANIC(tz.zone.free(pa + riscv::PGSIZE, 3), "misaligned/interior");
        }

        // Out-of-range free order.
        {
            TestZone tz{};
            tz.init(FIRST, LAST);
            tz.zone.add_free_range(FIRST, LAST);
            const Paddr pa = tz.zone.alloc(0);
            KTEST_EXPECT_PANIC(tz.zone.free(pa, MAX_ORDER + 1), "exceeds MAX_ORDER");
        }

        // Out-of-range allocation order.
        {
            TestZone tz{};
            tz.init(FIRST, LAST);
            tz.zone.add_free_range(FIRST, LAST);
            KTEST_EXPECT_PANIC((void)tz.zone.alloc(MAX_ORDER + 1), "exceeds MAX_ORDER");
        }

#ifndef NDEBUG
        // Wrong-order free: freeing a sub-page at order 0, then freeing the parent
        // block at order 2 must trigger the Debug descendant check.
        {
            TestZone tz{};
            tz.init(FIRST, LAST);
            tz.zone.add_free_range(FIRST, LAST);
            const Paddr pa = tz.zone.alloc(2);
            tz.zone.free(pa + riscv::PGSIZE, 0);
            KTEST_EXPECT_PANIC(tz.zone.free(pa, 2), "wrong-order free");
        }
#endif
    }

    [[= ktest::test]] static void randomized_stress() {
        constexpr uint64_t FIRST = 0x80005;
        constexpr uint64_t LAST = 0x80005 + 1500;
        TestZone tz{};
        tz.init(FIRST, LAST);
        tz.zone.add_free_range(FIRST, LAST);

        const BlockSnapshot initial = tz.snapshot_blocks();
        const size_t initial_pages = tz.zone.free_pages();

        size_t live_count = 0;
        uint64_t rng = 0x9e37'79b9'7f4a'7c15ull;
        size_t live_pages = 0;

        for(size_t step = 0; step < 5000; ++step) {
            const bool do_alloc = live_count == 0 || ((xorshift64(rng) % 100) < 55);
            if(do_alloc) {
                const size_t order = static_cast<size_t>(xorshift64(rng) % 7);
                const Paddr pa = tz.zone.alloc(order);
                if(!is_null(pa)) {
                    KTEST_ASSERT(tz.zone.contains(pa));
                    KTEST_ASSERT_EQ(to_uint64(pa) & (order_size(order) - 1), 0);
                    KTEST_ASSERT_LT(live_count, MAX_LIVE_BLOCKS);
                    const uint8_t pat = static_cast<uint8_t>(step & 0xffu);
                    std::byte* ptr = tz.page_ptr(pa);
                    const size_t bytes = static_cast<size_t>(order_size(order));
                    memset(ptr, pat, riscv::PGSIZE);
                    memset(ptr + bytes - riscv::PGSIZE, pat, riscv::PGSIZE);
                    g_live_scratch[live_count++] = {pa, order, pat};
                    live_pages += static_cast<size_t>(order_pages(order));
                }
            } else {
                const size_t idx = static_cast<size_t>(xorshift64(rng) % live_count);
                const live_block blk = g_live_scratch[idx];
                g_live_scratch[idx] = g_live_scratch[--live_count];

                const std::byte* ptr = tz.page_ptr(blk.pa);
                const size_t bytes = static_cast<size_t>(order_size(blk.order));
                KTEST_EXPECT_EQ(static_cast<uint8_t>(ptr[0]), blk.pattern);
                KTEST_EXPECT_EQ(static_cast<uint8_t>(ptr[riscv::PGSIZE - 1]), blk.pattern);
                KTEST_EXPECT_EQ(static_cast<uint8_t>(ptr[bytes - riscv::PGSIZE]), blk.pattern);
                KTEST_EXPECT_EQ(static_cast<uint8_t>(ptr[bytes - 1]), blk.pattern);

                tz.zone.free(blk.pa, blk.order);
                live_pages -= static_cast<size_t>(order_pages(blk.order));
            }

            KTEST_EXPECT_EQ(tz.zone.free_pages() + live_pages, initial_pages);
        }

        for(size_t i = 0; i < live_count; ++i) {
            tz.zone.free(g_live_scratch[i].pa, g_live_scratch[i].order);
        }
        KTEST_EXPECT_EQ(tz.zone.free_pages(), initial_pages);
        expect_blocks_eq(tz.snapshot_blocks(), initial);
    }
};

KTEST_SUITE(BuddySuite);

}  // namespace
