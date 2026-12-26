#include <cstddef>
#include <cstdint>
#include <span>

#include "mm/addr.h"
#include "mm/heap.h"
#include <gtest/gtest.h>

namespace {

TEST(AddrTest, StrongTypesAndAlignment) {
    static_assert(address_like<Paddr>);
    static_assert(address_like<Vaddr>);
    static_assert(!address_like<uint64_t>);

    EXPECT_TRUE(is_null(null_paddr()));
    EXPECT_FALSE(is_null(paddr(0x1000)));

    EXPECT_EQ(align_down(paddr(0)), paddr(0));
    EXPECT_EQ(align_up(paddr(0)), paddr(0));
    EXPECT_EQ(align_down(paddr(0x1fff)), paddr(0x1000));
    EXPECT_EQ(align_up(paddr(0x1001)), paddr(0x2000));

    // Wrap behavior documented on align_up() past UINT64_MAX - PGOFFSET_MASK.
    EXPECT_EQ(align_up(paddr(UINT64_MAX)), paddr(0));
    EXPECT_EQ(align_down(paddr(UINT64_MAX)), paddr(UINT64_MAX & ~riscv::PGOFFSET_MASK));

    int dummy = 0;
    EXPECT_EQ(to_pointer<int>(vaddr(&dummy)), &dummy);
}

TEST(AddrTest, RangeSaturationAndOverlap) {
    EXPECT_TRUE(range_fits(vaddr(0x1000), 0));
    EXPECT_TRUE(range_fits(vaddr(UINT64_MAX - 4096), 4096));
    EXPECT_FALSE(range_fits(vaddr(UINT64_MAX - 4095), 4096));
    EXPECT_EQ(range_end(vaddr(UINT64_MAX - 10), 100), vaddr(UINT64_MAX));

    // Empty ranges overlap nothing, even inside another range.
    EXPECT_FALSE(ranges_overlap(paddr(0x2000), paddr(0x2000), paddr(0x1000), paddr(0x3000)));
    EXPECT_FALSE(ranges_overlap(paddr(0x1000), paddr(0x2000), paddr(0x2000), paddr(0x3000)));
    EXPECT_TRUE(ranges_overlap(paddr(0x1000), paddr(0x2001), paddr(0x2000), paddr(0x3000)));

    EXPECT_FALSE(page_overlaps(paddr(0x4000), paddr(0x4000), 0));
    EXPECT_TRUE(page_overlaps(paddr(0x4000), paddr(0x4fff), 1));
    EXPECT_FALSE(page_overlaps(paddr(0x4000), paddr(0x5000), 1));
}

TEST(RangeSetTest, InsertCoalesceAndOverflow) {
    // Verify constexpr usability on both physical and virtual address sets.
    constexpr auto compute_merged = [] {
        PhysRangeSet<4> set{};
        bool ok = true;
        ok = ok && set.insert(paddr(0x3000), 0x1000);
        ok = ok && set.insert(paddr(0x1000), 0x2000);
        ok = ok && set.insert(paddr(0x5000), 0x1000);
        return ok ? set.size() : size_t{99};
    };
    static_assert(compute_merged() == 2);

    // Unsorted, duplicate, nested, adjacent, empty, and saturating-top intervals.
    PhysRangeSet<8> set{};
    EXPECT_TRUE(set.empty());
    EXPECT_TRUE(set.insert(paddr(0x9000), 0));
    EXPECT_TRUE(set.empty());
    EXPECT_TRUE(set.insert(paddr(UINT64_MAX - 0x500), 0x1000));
    EXPECT_TRUE(set.insert(paddr(0x3000), 0x1000));
    EXPECT_TRUE(set.insert(paddr(0x1000), 0x4000));
    EXPECT_TRUE(set.insert(paddr(0x5000), 0x1000));
    EXPECT_TRUE(set.insert(paddr(0x1000), 0x1000));
    EXPECT_TRUE(set.insert(paddr(UINT64_MAX - 0x800), 0x400));

    ASSERT_EQ(set.size(), size_t{2});
    EXPECT_EQ(set[0], (phys_range{paddr(0x1000), 0x5000}));
    EXPECT_EQ(set[1], (phys_range{paddr(UINT64_MAX - 0x800), 0x800}));

    // Full-capacity behavior: disjoint insert fails, adjacent/bridging succeeds
    // and reduces count.
    PhysRangeSet<3> bounded{};
    EXPECT_TRUE(bounded.insert(paddr(0x5000), 0x1000));
    EXPECT_TRUE(bounded.insert(paddr(0x1000), 0x1000));
    EXPECT_TRUE(bounded.insert(paddr(0x8000), 0x1000));
    EXPECT_EQ(bounded.size(), size_t{3});

    // Disjoint when full -> false, unchanged.
    EXPECT_FALSE(bounded.insert(paddr(0xc000), 0x1000));
    ASSERT_EQ(bounded.size(), size_t{3});

    // Adjacent to an existing entry when full -> merges in place.
    EXPECT_TRUE(bounded.insert(paddr(0x2000), 0x1000));
    ASSERT_EQ(bounded.size(), size_t{3});
    EXPECT_EQ(bounded[0], (phys_range{paddr(0x1000), 0x2000}));

    // Bridging two existing entries reduces count from 3 to 2.
    EXPECT_TRUE(bounded.insert(paddr(0x3000), 0x2000));
    ASSERT_EQ(bounded.size(), size_t{2});
    EXPECT_EQ(bounded[0], (phys_range{paddr(0x1000), 0x5000}));
    EXPECT_EQ(bounded[1], (phys_range{paddr(0x8000), 0x1000}));

    // Multi-range collapse across three existing entries.
    EXPECT_TRUE(bounded.insert(paddr(0xc000), 0x1000));
    ASSERT_EQ(bounded.size(), size_t{3});
    EXPECT_TRUE(bounded.insert(paddr(0x0000), 0xe000));
    ASSERT_EQ(bounded.size(), size_t{1});
    EXPECT_EQ(bounded[0], (phys_range{paddr(0x0000), 0xe000}));

    // Virtual address instantiation and overlaps() queries.
    VirtRangeSet<4> vset{};
    EXPECT_TRUE(vset.insert(vaddr(0x2000), 0x2000));
    EXPECT_TRUE(vset.insert(vaddr(0x6000), 0x1000));
    EXPECT_FALSE(vset.overlaps(vaddr(0x1000), 0x1000));
    EXPECT_TRUE(vset.overlaps(vaddr(0x1fff), 0x0002));
    EXPECT_FALSE(vset.overlaps(vaddr(0x4000), 0x2000));
    EXPECT_TRUE(vset.overlaps(vaddr(0x5000), 0x1001));
    EXPECT_FALSE(vset.overlaps(vaddr(0x2000), 0));
    vset.clear();
    EXPECT_TRUE(vset.empty());
    EXPECT_FALSE(vset.overlaps(vaddr(0x2000), 0x1000));
}

TEST(RangeSetTest, DifferenceAndPageAlignedCover) {
    // Disjoint, partial left/right, full cover, interior split, multi-cut.
    PhysRangeSet<8> base{};
    ASSERT_TRUE(base.insert(paddr(0x1000), 0x1000));
    ASSERT_TRUE(base.insert(paddr(0x3000), 0x5000));
    ASSERT_TRUE(base.insert(paddr(0x9000), 0x2000));
    ASSERT_TRUE(base.insert(paddr(0xc000), 0x1000));

    PhysRangeSet<8> cut{};
    ASSERT_TRUE(cut.insert(paddr(0x0500), 0x0500));  // before everything
    ASSERT_TRUE(cut.insert(paddr(0x2800), 0x1000));  // trims left of [0x3000, 0x8000)
    ASSERT_TRUE(cut.insert(paddr(0x4000), 0x1000));  // punches hole in [0x3800, 0x8000)
    ASSERT_TRUE(cut.insert(paddr(0x6000), 0x0800));  // second hole
    ASSERT_TRUE(cut.insert(paddr(0x7800), 0x1000));  // trims right of [0x6800, 0x8000)
    ASSERT_TRUE(cut.insert(paddr(0x9000), 0x2000));  // covers [0x9000, 0xb000) completely
    ASSERT_TRUE(cut.insert(paddr(0xe000), 0x1000));  // after everything

    phys_range out[16]{};
    size_t count = 0;
    base.for_each_difference(cut, [&](const phys_range& r) noexcept { out[count++] = r; });
    ASSERT_EQ(count, size_t{5});
    EXPECT_EQ(out[0], (phys_range{paddr(0x1000), 0x1000}));
    EXPECT_EQ(out[1], (phys_range{paddr(0x3800), 0x0800}));
    EXPECT_EQ(out[2], (phys_range{paddr(0x5000), 0x1000}));
    EXPECT_EQ(out[3], (phys_range{paddr(0x6800), 0x1000}));
    EXPECT_EQ(out[4], (phys_range{paddr(0xc000), 0x1000}));

    // Single-range overload matches full subtraction for [0x3000, 0x8000).
    size_t single_count = 0;
    phys_range single_out[8]{};
    for_each_subtracted_range(
        paddr(0x3000),
        paddr(0x8000),
        cut.span(),
        [&](const phys_range& r) noexcept { single_out[single_count++] = r; });
    ASSERT_EQ(single_count, size_t{3});
    EXPECT_EQ(single_out[0], (phys_range{paddr(0x3800), 0x0800}));
    EXPECT_EQ(single_out[1], (phys_range{paddr(0x5000), 0x1000}));
    EXPECT_EQ(single_out[2], (phys_range{paddr(0x6800), 0x1000}));

    // Empty / inverted single range visits nothing.
    size_t empty_calls = 0;
    for_each_subtracted_range(paddr(0x5000), paddr(0x5000), cut.span(), [&](const phys_range&) {
        ++empty_calls;
    });
    for_each_subtracted_range(paddr(0x6000), paddr(0x5000), cut.span(), [&](const phys_range&) {
        ++empty_calls;
    });
    EXPECT_EQ(empty_calls, size_t{0});

    // Empty cut leaves base unchanged; empty base emits nothing.
    size_t unchanged = 0;
    base.for_each_difference(std::span<const phys_range>{},
                             [&](const phys_range&) { ++unchanged; });
    EXPECT_EQ(unchanged, base.size());
    size_t none = 0;
    PhysRangeSet<4>{}.for_each_difference(cut, [&](const phys_range&) { ++none; });
    EXPECT_EQ(none, size_t{0});

    // page_aligned_cover: zero-size, aligned, unaligned, saturating top, and
    // degenerate {UINT64_MAX, nonzero} saturated-to-empty range.
    EXPECT_EQ(page_aligned_cover(paddr(0x1234), 0), (phys_range{paddr(0x1000), 0}));
    EXPECT_EQ(page_aligned_cover(paddr(UINT64_MAX), 1),
              (phys_range{align_down(paddr(UINT64_MAX)), 0}));
    EXPECT_EQ(page_aligned_cover(paddr(0x2000), 0x3000), (phys_range{paddr(0x2000), 0x3000}));
    EXPECT_EQ(page_aligned_cover(paddr(0x2100), 0x1000), (phys_range{paddr(0x2000), 0x2000}));
    const phys_range top = page_aligned_cover(paddr(UINT64_MAX - 0x200), 0x1000);
    EXPECT_EQ(top.base, paddr(UINT64_MAX & ~riscv::PGOFFSET_MASK));
    EXPECT_EQ(range_end(top.base, top.size), paddr(UINT64_MAX));

    // Direct-map exclusion scenario: subtract page 0 and unaligned no-map from
    // usable U reserved (with RAM starting at 0x0).
    PhysRangeSet<4> raw{};
    ASSERT_TRUE(raw.insert(paddr(0x0000), 0x10000));
    ASSERT_TRUE(raw.insert(paddr(0x4100), 0x0800));
    PhysRangeSet<4> excl{};
    ASSERT_TRUE(excl.insert(paddr(0), riscv::PGSIZE));
    ASSERT_TRUE(excl.insert(page_aligned_cover(paddr(0x4100), 0x0800)));

    size_t final_count = 0;
    phys_range final_out[4]{};
    raw.for_each_difference(excl,
                            [&](const phys_range& r) noexcept { final_out[final_count++] = r; });
    ASSERT_EQ(final_count, size_t{2});
    EXPECT_EQ(final_out[0], (phys_range{paddr(0x1000), 0x3000}));
    EXPECT_EQ(final_out[1], (phys_range{paddr(0x5000), 0xb000}));
}

TEST(HeapMathTest, SizeClassesExhaustive) {
    EXPECT_EQ(heap::allocation_size(0), size_t{16});
    EXPECT_EQ(heap::class_of(0), size_t{0});

    for(size_t req = 1; req <= heap::MAX_SIZE; ++req) {
        const size_t cls = heap::class_of(req);
        ASSERT_LT(cls, heap::CLASS_COUNT);
        const size_t slot = heap::class_size(cls);
        EXPECT_GE(slot, req);
        EXPECT_EQ(slot, heap::allocation_size(req));
        if(cls > 0) {
            EXPECT_LT(heap::class_size(cls - 1), req);
        }
    }
}

TEST(HeapMathTest, AlignedClassAndFragmentation) {
    for(size_t req = 0; req <= heap::MAX_SIZE; ++req) {
        if(req >= 33) {
            const size_t slot = heap::class_size(heap::class_of(req));
            EXPECT_LT((slot - req) * 3, slot) << "req=" << req << " slot=" << slot;
        }
        for(size_t align = 1; align <= heap::MAX_SIZE; align <<= 1) {
            const size_t cls = heap::class_of(req, align);
            ASSERT_LT(cls, heap::CLASS_COUNT) << "req=" << req << " align=" << align;
            const size_t slot = heap::class_size(cls);
            EXPECT_GE(slot, req) << "req=" << req << " align=" << align;
            EXPECT_EQ(slot % align, size_t{0}) << "req=" << req << " align=" << align;
            for(size_t prev = 0; prev < cls; ++prev) {
                const size_t prev_slot = heap::class_size(prev);
                EXPECT_TRUE(prev_slot < req || prev_slot % align != 0)
                    << "req=" << req << " align=" << align << " prev=" << prev;
            }
        }
    }
}

}  // namespace
