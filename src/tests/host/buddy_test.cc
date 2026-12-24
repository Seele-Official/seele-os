#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "arch/riscv.h"
#include "mm/addr.h"
#include "mm/buddy.h"
#include <gtest/gtest.h>

namespace {

using namespace phymem::detail;

struct TestZone {
    BuddyZone zone{};
    std::vector<std::byte> raw_mem{};
    std::byte* mem_base = nullptr;
    std::vector<uint64_t> bitmap{};

    TestZone(uint64_t first_pfn, uint64_t last_pfn) {
        const size_t pages = static_cast<size_t>(last_pfn - first_pfn);
        const size_t bytes = pages * riscv::PGSIZE;
        raw_mem.resize(bytes + riscv::PGSIZE);
        uintptr_t addr = reinterpret_cast<uintptr_t>(raw_mem.data());
        addr = (addr + riscv::PGOFFSET_MASK) & ~riscv::PGOFFSET_MASK;
        mem_base = reinterpret_cast<std::byte*>(addr);

        // Pre-fill with a non-zero pattern to verify init() clears all bits.
        const size_t words = BuddyZone::bitmap_words(first_pfn, last_pfn);
        bitmap.assign(words, 0xdead'beef'cafe'babeull);
        zone.init(first_pfn, last_pfn, mem_base, bitmap);
    }

    [[nodiscard]] std::byte* page_ptr(Paddr pa) const {
        const uint64_t pfn = to_uint64(pa) >> riscv::PGSHIFT;
        const uint64_t first_pfn = to_uint64(zone.first()) >> riscv::PGSHIFT;
        return mem_base + static_cast<size_t>(pfn - first_pfn) * riscv::PGSIZE;
    }

    [[nodiscard]] std::vector<size_t> snapshot_blocks() const {
        std::vector<size_t> counts(ORDER_COUNT);
        for(size_t o = 0; o <= MAX_ORDER; ++o) {
            counts[o] = zone.free_blocks(o);
        }
        return counts;
    }
};

uint64_t xorshift64(uint64_t& state) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

TEST(BuddyTest, BitmapSizingAndAlignment) {
    constexpr uint64_t M = MAX_ORDER_PAGES;

    // Empty / invalid / overflowing ranges report 0 words.
    EXPECT_EQ(BuddyZone::bitmap_words(100, 100), size_t{0});
    EXPECT_EQ(BuddyZone::bitmap_words(200, 100), size_t{0});
    EXPECT_EQ(BuddyZone::bitmap_words(100, UINT64_MAX), size_t{0});

    // Exact 1 * MAX_ORDER_PAGES frame: is_free has 2M - 1 bits.
    const size_t expected_one_frame_bits = 2 * static_cast<size_t>(M) - 1;
    const size_t expected_one_frame_words = (expected_one_frame_bits + 63) / 64;
    EXPECT_EQ(BuddyZone::bitmap_words(0, M), expected_one_frame_words);
    EXPECT_EQ(BuddyZone::bitmap_bytes(0, M), expected_one_frame_words * sizeof(uint64_t));

    // A single page rounds outward to one MAX_ORDER_PAGES coordinate frame.
    EXPECT_EQ(BuddyZone::bitmap_words(5, 6), expected_one_frame_words);
    EXPECT_EQ(BuddyZone::bitmap_words(0x80003, 0x80004), expected_one_frame_words);

    // Crossing a MAX_ORDER_PAGES boundary spans two coordinate frames.
    const size_t expected_two_frame_bits = 2 * expected_one_frame_bits;
    const size_t expected_two_frame_words = (expected_two_frame_bits + 63) / 64;
    EXPECT_EQ(BuddyZone::bitmap_words(M - 1, M + 1), expected_two_frame_words);
    EXPECT_EQ(BuddyZone::bitmap_words(0, 2 * M), expected_two_frame_words);
}

TEST(BuddyTest, SplitAndCoalesceAllOrders) {
    constexpr uint64_t BASE_PFN = 0x80000;
    constexpr uint64_t PAGES = 2 * MAX_ORDER_PAGES;
    TestZone tz{BASE_PFN, BASE_PFN + PAGES};
    tz.zone.add_free_range(BASE_PFN, BASE_PFN + PAGES);

    const auto initial = tz.snapshot_blocks();
    EXPECT_EQ(tz.zone.free_pages(), static_cast<size_t>(PAGES));
    EXPECT_EQ(tz.zone.free_blocks(MAX_ORDER), size_t{2});

    for(size_t order = 0; order <= MAX_ORDER; ++order) {
        const Paddr pa = tz.zone.alloc(order);
        ASSERT_FALSE(is_null(pa));
        EXPECT_EQ(to_uint64(pa) & (order_size(order) - 1), uint64_t{0});
        EXPECT_EQ(tz.zone.free_pages(), static_cast<size_t>(PAGES - order_pages(order)));

        // Splitting one MAX_ORDER block leaves exactly one buddy at each order
        // from `order` up to MAX_ORDER - 1, plus the untouched second root block.
        for(size_t k = 0; k < order; ++k) {
            EXPECT_EQ(tz.zone.free_blocks(k), size_t{0});
        }
        for(size_t k = order; k < MAX_ORDER; ++k) {
            EXPECT_EQ(tz.zone.free_blocks(k), size_t{1});
        }
        EXPECT_EQ(tz.zone.free_blocks(MAX_ORDER), size_t{1});

        tz.zone.free(pa, order);
        EXPECT_EQ(tz.zone.free_pages(), static_cast<size_t>(PAGES));
        EXPECT_EQ(tz.snapshot_blocks(), initial);
    }

    // Exhausting MAX_ORDER returns null_paddr() on the third request.
    const Paddr b0 = tz.zone.alloc(MAX_ORDER);
    const Paddr b1 = tz.zone.alloc(MAX_ORDER);
    const Paddr b2 = tz.zone.alloc(MAX_ORDER);
    EXPECT_FALSE(is_null(b0));
    EXPECT_FALSE(is_null(b1));
    EXPECT_TRUE(is_null(b2));
    EXPECT_EQ(tz.zone.free_pages(), size_t{0});

    tz.zone.free(b1, MAX_ORDER);
    tz.zone.free(b0, MAX_ORDER);
    EXPECT_EQ(tz.snapshot_blocks(), initial);
}

TEST(BuddyTest, UnalignedBankBoundariesAndGhostPages) {
    constexpr uint64_t FIRST_PFN = 0x80003;
    constexpr uint64_t LAST_PFN = 0x80000 + 2500;
    constexpr size_t TOTAL_PAGES = static_cast<size_t>(LAST_PFN - FIRST_PFN);

    TestZone tz{FIRST_PFN, LAST_PFN};
    tz.zone.add_free_range(FIRST_PFN, LAST_PFN);

    const auto initial = tz.snapshot_blocks();
    EXPECT_EQ(tz.zone.free_pages(), TOTAL_PAGES);

    std::vector<Paddr> allocated;
    allocated.reserve(TOTAL_PAGES);

    for(size_t i = 0; i < TOTAL_PAGES; ++i) {
        const Paddr pa = tz.zone.alloc(0);
        ASSERT_FALSE(is_null(pa)) << "exhausted early at i=" << i;
        ASSERT_TRUE(tz.zone.contains(pa));
        const uint64_t pfn = to_uint64(pa) >> riscv::PGSHIFT;
        EXPECT_GE(pfn, FIRST_PFN);
        EXPECT_LT(pfn, LAST_PFN);

        const uint64_t tag = 0xa5a5'0000'0000'0000ull | pfn;
        std::byte* ptr = tz.page_ptr(pa);
        std::memcpy(ptr, &tag, sizeof(tag));
        std::memcpy(ptr + riscv::PGSIZE - sizeof(tag), &tag, sizeof(tag));
        allocated.push_back(pa);
    }

    EXPECT_TRUE(is_null(tz.zone.alloc(0)));
    EXPECT_EQ(tz.zone.free_pages(), size_t{0});

    // Verify no page overwrote another.
    for(const Paddr pa: allocated) {
        const uint64_t pfn = to_uint64(pa) >> riscv::PGSHIFT;
        const uint64_t expected = 0xa5a5'0000'0000'0000ull | pfn;
        uint64_t head = 0;
        uint64_t tail = 0;
        const std::byte* ptr = tz.page_ptr(pa);
        std::memcpy(&head, ptr, sizeof(head));
        std::memcpy(&tail, ptr + riscv::PGSIZE - sizeof(tail), sizeof(tail));
        EXPECT_EQ(head, expected);
        EXPECT_EQ(tail, expected);
    }

    // Free in scrambled order and verify full coalescing back to initial state.
    uint64_t rng = 0x1234'5678'9abc'def0ull;
    for(size_t i = allocated.size(); i > 1; --i) {
        const size_t j = static_cast<size_t>(xorshift64(rng) % i);
        std::swap(allocated[i - 1], allocated[j]);
    }
    for(const Paddr pa: allocated) {
        tz.zone.free(pa);
    }

    EXPECT_EQ(tz.zone.free_pages(), TOTAL_PAGES);
    EXPECT_EQ(tz.snapshot_blocks(), initial);
}

TEST(BuddyTest, HolesAndDeferredBootStackCoalescing) {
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

    TestZone tz{FIRST, LAST};
    tz.zone.add_free_range(STACK_HI, 0x80200);
    tz.zone.add_free_range(0x80205, LAST);

    const size_t initial_free = (0x80200 - STACK_HI) + (LAST - 0x80205);
    EXPECT_EQ(tz.zone.free_pages(), initial_free);

    // Free boot stack pages out of order using single-argument free(Paddr).
    std::vector<uint64_t> stack_pfns;
    for(uint64_t p = STACK_LO; p < STACK_HI; ++p) {
        stack_pfns.push_back(p);
    }
    uint64_t rng = 0xcafe'babe'0123'4567ull;
    for(size_t i = stack_pfns.size(); i > 1; --i) {
        const size_t j = static_cast<size_t>(xorshift64(rng) % i);
        std::swap(stack_pfns[i - 1], stack_pfns[j]);
    }
    for(const uint64_t pfn: stack_pfns) {
        tz.zone.free(paddr(pfn << riscv::PGSHIFT));
    }

    EXPECT_EQ(tz.zone.free_pages(), initial_free + (STACK_HI - STACK_LO));

    // After boot stacks coalesce with [STACK_HI, 0x80200), the entire
    // [0x80010, 0x80200) span must contain a single 256-page (order 8) block
    // at 0x80100 and a 128-page (order 7) block at 0x80080.
    // Rebuilding an identical reference zone checks exact canonical coalescing.
    TestZone ref{FIRST, LAST};
    ref.zone.add_free_range(STACK_LO, 0x80200);
    ref.zone.add_free_range(0x80205, LAST);
    EXPECT_EQ(tz.snapshot_blocks(), ref.snapshot_blocks());
}

TEST(BuddyTest, ExplicitOrderFreeAndCoalescing) {
    constexpr uint64_t FIRST = 0x90000;
    constexpr uint64_t LAST = 0x90400;
    TestZone tz{FIRST, LAST};
    tz.zone.add_free_range(FIRST, LAST);
    const auto initial = tz.snapshot_blocks();

    struct Hold {
        Paddr pa;
        size_t order;
    };

    std::vector<Hold> holds;
    for(const size_t o: {size_t{0}, size_t{0}, size_t{1}, size_t{2}, size_t{3}, size_t{4}}) {
        const Paddr pa = tz.zone.alloc(o);
        ASSERT_FALSE(is_null(pa));
        EXPECT_EQ(to_uint64(pa) & (order_size(o) - 1), uint64_t{0});
        holds.push_back({pa, o});
    }

    for(const Hold& hold: holds) {
        tz.zone.free(hold.pa, hold.order);
    }

    EXPECT_EQ(tz.snapshot_blocks(), initial);
}

TEST(BuddyTest, DeathChecks) {
    constexpr uint64_t FIRST = 0x80000;
    constexpr uint64_t LAST = 0x80400;

    // Double-free at order 0 (hold buddy so the first free stays at order 0).
    EXPECT_DEATH(([&] {
                     TestZone tz{FIRST, LAST};
                     tz.zone.add_free_range(FIRST, LAST);
                     const Paddr pa = tz.zone.alloc(0);
                     const Paddr buddy = tz.zone.alloc(0);
                     (void)buddy;
                     tz.zone.free(pa, 0);
                     tz.zone.free(pa, 0);
                 })(),
                 "double free");

    // Double-free at order 3 (hold buddy so the first free stays at order 3).
    EXPECT_DEATH(([&] {
                     TestZone tz{FIRST, LAST};
                     tz.zone.add_free_range(FIRST, LAST);
                     const Paddr pa = tz.zone.alloc(3);
                     const Paddr buddy = tz.zone.alloc(3);
                     (void)buddy;
                     tz.zone.free(pa, 3);
                     tz.zone.free(pa, 3);
                 })(),
                 "double free");

    // Double-free after coalescing back to MAX_ORDER (ancestor is_free check).
    EXPECT_DEATH(([&] {
                     TestZone tz{FIRST, LAST};
                     tz.zone.add_free_range(FIRST, LAST);
                     const Paddr pa = tz.zone.alloc(3);
                     tz.zone.free(pa, 3);
                     tz.zone.free(pa, 3);
                 })(),
                 "double free");

    // Double-free of an order-0 page inside a coalesced larger free block.
    EXPECT_DEATH(([&] {
                     TestZone tz{FIRST, LAST};
                     tz.zone.add_free_range(FIRST, LAST);
                     const Paddr pa = tz.zone.alloc(3);
                     tz.zone.free(pa, 3);
                     tz.zone.free(pa + riscv::PGSIZE, 0);
                 })(),
                 "double free");

    // Misaligned / interior page for order > 0.
    EXPECT_DEATH(([&] {
                     TestZone tz{FIRST, LAST};
                     tz.zone.add_free_range(FIRST, LAST);
                     const Paddr pa = tz.zone.alloc(3);
                     tz.zone.free(pa + riscv::PGSIZE, 3);
                 })(),
                 "misaligned/interior");

    // Out-of-range free order.
    EXPECT_DEATH(([&] {
                     TestZone tz{FIRST, LAST};
                     tz.zone.add_free_range(FIRST, LAST);
                     const Paddr pa = tz.zone.alloc(0);
                     tz.zone.free(pa, MAX_ORDER + 1);
                 })(),
                 "exceeds MAX_ORDER");

    // Out-of-range allocation order.
    EXPECT_DEATH(([&] {
                     TestZone tz{FIRST, LAST};
                     tz.zone.add_free_range(FIRST, LAST);
                     (void)tz.zone.alloc(MAX_ORDER + 1);
                 })(),
                 "exceeds MAX_ORDER");

    // Wrong-order free: freeing a sub-page at order 0, then freeing the parent
    // block at order 2 must trigger the Debug descendant check.
    EXPECT_DEATH(([&] {
                     TestZone tz{FIRST, LAST};
                     tz.zone.add_free_range(FIRST, LAST);
                     const Paddr pa = tz.zone.alloc(2);
                     tz.zone.free(pa + riscv::PGSIZE, 0);
                     tz.zone.free(pa, 2);
                 })(),
                 "wrong-order free");
}

TEST(BuddyTest, RandomizedStress) {
    constexpr uint64_t FIRST = 0x80005;
    constexpr uint64_t LAST = 0x80005 + 1500;
    TestZone tz{FIRST, LAST};
    tz.zone.add_free_range(FIRST, LAST);

    const auto initial = tz.snapshot_blocks();
    const size_t initial_pages = tz.zone.free_pages();

    struct LiveBlock {
        Paddr pa;
        size_t order;
        uint8_t pattern;
    };

    std::vector<LiveBlock> live;
    uint64_t rng = 0x9e37'79b9'7f4a'7c15ull;
    size_t live_pages = 0;

    for(size_t step = 0; step < 5000; ++step) {
        const bool do_alloc = live.empty() || ((xorshift64(rng) % 100) < 55);
        if(do_alloc) {
            const size_t order = static_cast<size_t>(xorshift64(rng) % 7);
            const Paddr pa = tz.zone.alloc(order);
            if(!is_null(pa)) {
                ASSERT_TRUE(tz.zone.contains(pa));
                ASSERT_EQ(to_uint64(pa) & (order_size(order) - 1), uint64_t{0});
                const uint8_t pat = static_cast<uint8_t>(step & 0xffu);
                std::byte* ptr = tz.page_ptr(pa);
                const size_t bytes = static_cast<size_t>(order_size(order));
                std::memset(ptr, pat, riscv::PGSIZE);
                std::memset(ptr + bytes - riscv::PGSIZE, pat, riscv::PGSIZE);
                live.push_back({pa, order, pat});
                live_pages += static_cast<size_t>(order_pages(order));
            }
        } else {
            const size_t idx = static_cast<size_t>(xorshift64(rng) % live.size());
            const LiveBlock blk = live[idx];
            live[idx] = live.back();
            live.pop_back();

            const std::byte* ptr = tz.page_ptr(blk.pa);
            const size_t bytes = static_cast<size_t>(order_size(blk.order));
            EXPECT_EQ(static_cast<uint8_t>(ptr[0]), blk.pattern);
            EXPECT_EQ(static_cast<uint8_t>(ptr[riscv::PGSIZE - 1]), blk.pattern);
            EXPECT_EQ(static_cast<uint8_t>(ptr[bytes - riscv::PGSIZE]), blk.pattern);
            EXPECT_EQ(static_cast<uint8_t>(ptr[bytes - 1]), blk.pattern);

            tz.zone.free(blk.pa, blk.order);
            live_pages -= static_cast<size_t>(order_pages(blk.order));
        }

        EXPECT_EQ(tz.zone.free_pages() + live_pages, initial_pages);
    }

    for(const LiveBlock& blk: live) {
        tz.zone.free(blk.pa, blk.order);
    }
    EXPECT_EQ(tz.zone.free_pages(), initial_pages);
    EXPECT_EQ(tz.snapshot_blocks(), initial);
}

}  // namespace
