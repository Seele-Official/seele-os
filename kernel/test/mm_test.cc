#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <string_view>
#include <utility>
#include <string.h>

#include "linker.h"
#include "arch/hart.h"
#include "arch/riscv.h"
#include "mm/addr.h"
#include "mm/heap.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "test/ktest.h"
#include "util/format.h"
#include "util/static_str.h"
#include "util/unique_ptr.h"
#include "util/unique_resource.h"

namespace {

struct[[= ktest::suite{"mm"}]] MmSuite {
    [[= ktest::test]] static void addr_ranges() {
        KTEST_EXPECT_EQ(align_down(paddr(0x8000'1234)), paddr(0x8000'1000));
        KTEST_EXPECT_EQ(align_up(paddr(0x8000'1234)), paddr(0x8000'2000));
        KTEST_EXPECT_EQ(align_up(vaddr(0x8000'1000)), vaddr(0x8000'1000));
        KTEST_EXPECT(is_page_aligned(paddr(0x8000'0000)));
        KTEST_EXPECT(!is_page_aligned(paddr(0x8000'0001)));

        // Saturating upper bound near UINT64_MAX.
        KTEST_EXPECT(!range_fits(paddr(UINT64_MAX - 15), 32));
        KTEST_EXPECT_EQ(range_end(paddr(UINT64_MAX - 15), 32), paddr(UINT64_MAX));

        KTEST_EXPECT(ranges_overlap(paddr(0x1000), paddr(0x3000), paddr(0x2000), paddr(0x4000)));
        KTEST_EXPECT(!ranges_overlap(paddr(0x1000), paddr(0x2000), paddr(0x2000), paddr(0x3000)));
        KTEST_EXPECT(page_overlaps(paddr(0x2000), paddr(0x2fff), 4));
        KTEST_EXPECT(!page_overlaps(paddr(0x2000), paddr(0x3000), 4));

        PhysRangeSet<8> set{};
        KTEST_EXPECT(set.insert(paddr(0x5000), 0x1000));
        KTEST_EXPECT(set.insert(paddr(0x1000), 0x2000));
        KTEST_EXPECT(set.insert(paddr(0x2800), 0x1800));
        KTEST_EXPECT(set.insert(paddr(0x4000), 0x0800));
        KTEST_ASSERT_EQ(set.size(), size_t{2});
        KTEST_EXPECT_EQ(set[0].base, paddr(0x1000));
        KTEST_EXPECT_EQ(set[0].size, uint64_t{0x3800});
        KTEST_EXPECT_EQ(set[1].base, paddr(0x5000));
        KTEST_EXPECT_EQ(set[1].size, uint64_t{0x1000});
        KTEST_EXPECT(set.overlaps(paddr(0x4000), 0x1000));
        KTEST_EXPECT(!set.overlaps(paddr(0x4800), 0x0800));
    }

    [[= ktest::test]] static void addr_strong_types_and_alignment() {
        static_assert(address_like<Paddr>);
        static_assert(address_like<Vaddr>);
        static_assert(!address_like<uint64_t>);

        KTEST_EXPECT(is_null(null_paddr()));
        KTEST_EXPECT(!is_null(paddr(0x1000)));

        KTEST_EXPECT_EQ(align_down(paddr(0)), paddr(0));
        KTEST_EXPECT_EQ(align_up(paddr(0)), paddr(0));
        KTEST_EXPECT_EQ(align_down(paddr(0x1fff)), paddr(0x1000));
        KTEST_EXPECT_EQ(align_up(paddr(0x1001)), paddr(0x2000));

        // Wrap behavior documented on align_up() past UINT64_MAX - PGOFFSET_MASK.
        KTEST_EXPECT_EQ(align_up(paddr(UINT64_MAX)), paddr(0));
        KTEST_EXPECT_EQ(align_down(paddr(UINT64_MAX)), paddr(UINT64_MAX & ~riscv::PGOFFSET_MASK));

        int dummy = 0;
        KTEST_EXPECT_EQ(to_pointer<int>(vaddr(&dummy)), &dummy);
    }

    [[= ktest::test]] static void addr_range_saturation_and_overlap() {
        KTEST_EXPECT(range_fits(vaddr(0x1000), 0));
        KTEST_EXPECT(range_fits(vaddr(UINT64_MAX - 4096), 4096));
        KTEST_EXPECT(!range_fits(vaddr(UINT64_MAX - 4095), 4096));
        KTEST_EXPECT_EQ(range_end(vaddr(UINT64_MAX - 10), 100), vaddr(UINT64_MAX));

        // Empty ranges overlap nothing, even inside another range.
        KTEST_EXPECT(!ranges_overlap(paddr(0x2000), paddr(0x2000), paddr(0x1000), paddr(0x3000)));
        KTEST_EXPECT(!ranges_overlap(paddr(0x1000), paddr(0x2000), paddr(0x2000), paddr(0x3000)));
        KTEST_EXPECT(ranges_overlap(paddr(0x1000), paddr(0x2001), paddr(0x2000), paddr(0x3000)));

        KTEST_EXPECT(!page_overlaps(paddr(0x4000), paddr(0x4000), 0));
        KTEST_EXPECT(page_overlaps(paddr(0x4000), paddr(0x4fff), 1));
        KTEST_EXPECT(!page_overlaps(paddr(0x4000), paddr(0x5000), 1));
    }

    [[= ktest::test]] static void range_set_insert_coalesce_and_overflow() {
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
        KTEST_EXPECT(set.empty());
        KTEST_EXPECT(set.insert(paddr(0x9000), 0));
        KTEST_EXPECT(set.empty());
        KTEST_EXPECT(set.insert(paddr(UINT64_MAX - 0x500), 0x1000));
        KTEST_EXPECT(set.insert(paddr(0x3000), 0x1000));
        KTEST_EXPECT(set.insert(paddr(0x1000), 0x4000));
        KTEST_EXPECT(set.insert(paddr(0x5000), 0x1000));
        KTEST_EXPECT(set.insert(paddr(0x1000), 0x1000));
        KTEST_EXPECT(set.insert(paddr(UINT64_MAX - 0x800), 0x400));

        KTEST_ASSERT_EQ(set.size(), size_t{2});
        KTEST_EXPECT_EQ(set[0], (phys_range{paddr(0x1000), 0x5000}));
        KTEST_EXPECT_EQ(set[1], (phys_range{paddr(UINT64_MAX - 0x800), 0x800}));

        // Full-capacity behavior: disjoint insert fails, adjacent/bridging succeeds
        // and reduces count.
        PhysRangeSet<3> bounded{};
        KTEST_EXPECT(bounded.insert(paddr(0x5000), 0x1000));
        KTEST_EXPECT(bounded.insert(paddr(0x1000), 0x1000));
        KTEST_EXPECT(bounded.insert(paddr(0x8000), 0x1000));
        KTEST_EXPECT_EQ(bounded.size(), size_t{3});

        // Disjoint when full -> false, unchanged.
        KTEST_EXPECT(!bounded.insert(paddr(0xc000), 0x1000));
        KTEST_ASSERT_EQ(bounded.size(), size_t{3});

        // Adjacent to an existing entry when full -> merges in place.
        KTEST_EXPECT(bounded.insert(paddr(0x2000), 0x1000));
        KTEST_ASSERT_EQ(bounded.size(), size_t{3});
        KTEST_EXPECT_EQ(bounded[0], (phys_range{paddr(0x1000), 0x2000}));

        // Bridging two existing entries reduces count from 3 to 2.
        KTEST_EXPECT(bounded.insert(paddr(0x3000), 0x2000));
        KTEST_ASSERT_EQ(bounded.size(), size_t{2});
        KTEST_EXPECT_EQ(bounded[0], (phys_range{paddr(0x1000), 0x5000}));
        KTEST_EXPECT_EQ(bounded[1], (phys_range{paddr(0x8000), 0x1000}));

        // Multi-range collapse across three existing entries.
        KTEST_EXPECT(bounded.insert(paddr(0xc000), 0x1000));
        KTEST_ASSERT_EQ(bounded.size(), size_t{3});
        KTEST_EXPECT(bounded.insert(paddr(0x0000), 0xe000));
        KTEST_ASSERT_EQ(bounded.size(), size_t{1});
        KTEST_EXPECT_EQ(bounded[0], (phys_range{paddr(0x0000), 0xe000}));

        // Virtual address instantiation and overlaps() queries.
        VirtRangeSet<4> vset{};
        KTEST_EXPECT(vset.insert(vaddr(0x2000), 0x2000));
        KTEST_EXPECT(vset.insert(vaddr(0x6000), 0x1000));
        KTEST_EXPECT(!vset.overlaps(vaddr(0x1000), 0x1000));
        KTEST_EXPECT(vset.overlaps(vaddr(0x1fff), 0x0002));
        KTEST_EXPECT(!vset.overlaps(vaddr(0x4000), 0x2000));
        KTEST_EXPECT(vset.overlaps(vaddr(0x5000), 0x1001));
        KTEST_EXPECT(!vset.overlaps(vaddr(0x2000), 0));
        vset.clear();
        KTEST_EXPECT(vset.empty());
        KTEST_EXPECT(!vset.overlaps(vaddr(0x2000), 0x1000));
    }

    [[= ktest::test]] static void range_set_difference_and_cover() {
        // Disjoint, partial left/right, full cover, interior split, multi-cut.
        PhysRangeSet<8> base{};
        KTEST_ASSERT(base.insert(paddr(0x1000), 0x1000));
        KTEST_ASSERT(base.insert(paddr(0x3000), 0x5000));
        KTEST_ASSERT(base.insert(paddr(0x9000), 0x2000));
        KTEST_ASSERT(base.insert(paddr(0xc000), 0x1000));

        PhysRangeSet<8> cut{};
        KTEST_ASSERT(cut.insert(paddr(0x0500), 0x0500));  // before everything
        KTEST_ASSERT(cut.insert(paddr(0x2800), 0x1000));  // trims left of [0x3000, 0x8000)
        KTEST_ASSERT(cut.insert(paddr(0x4000), 0x1000));  // punches hole in [0x3800, 0x8000)
        KTEST_ASSERT(cut.insert(paddr(0x6000), 0x0800));  // second hole
        KTEST_ASSERT(cut.insert(paddr(0x7800), 0x1000));  // trims right of [0x6800, 0x8000)
        KTEST_ASSERT(cut.insert(paddr(0x9000), 0x2000));  // covers [0x9000, 0xb000) completely
        KTEST_ASSERT(cut.insert(paddr(0xe000), 0x1000));  // after everything

        phys_range out[16]{};
        size_t count = 0;
        base.for_each_difference(cut, [&](const phys_range& r) noexcept { out[count++] = r; });
        KTEST_ASSERT_EQ(count, size_t{5});
        KTEST_EXPECT_EQ(out[0], (phys_range{paddr(0x1000), 0x1000}));
        KTEST_EXPECT_EQ(out[1], (phys_range{paddr(0x3800), 0x0800}));
        KTEST_EXPECT_EQ(out[2], (phys_range{paddr(0x5000), 0x1000}));
        KTEST_EXPECT_EQ(out[3], (phys_range{paddr(0x6800), 0x1000}));
        KTEST_EXPECT_EQ(out[4], (phys_range{paddr(0xc000), 0x1000}));

        // Single-range overload matches full subtraction for [0x3000, 0x8000).
        size_t single_count = 0;
        phys_range single_out[8]{};
        for_each_subtracted_range(
            paddr(0x3000),
            paddr(0x8000),
            cut.span(),
            [&](const phys_range& r) noexcept { single_out[single_count++] = r; });
        KTEST_ASSERT_EQ(single_count, size_t{3});
        KTEST_EXPECT_EQ(single_out[0], (phys_range{paddr(0x3800), 0x0800}));
        KTEST_EXPECT_EQ(single_out[1], (phys_range{paddr(0x5000), 0x1000}));
        KTEST_EXPECT_EQ(single_out[2], (phys_range{paddr(0x6800), 0x1000}));

        // Empty / inverted single range visits nothing.
        size_t empty_calls = 0;
        for_each_subtracted_range(paddr(0x5000), paddr(0x5000), cut.span(), [&](const phys_range&) {
            ++empty_calls;
        });
        for_each_subtracted_range(paddr(0x6000), paddr(0x5000), cut.span(), [&](const phys_range&) {
            ++empty_calls;
        });
        KTEST_EXPECT_EQ(empty_calls, size_t{0});

        // Empty cut leaves base unchanged; empty base emits nothing.
        size_t unchanged = 0;
        base.for_each_difference(std::span<const phys_range>{},
                                 [&](const phys_range&) { ++unchanged; });
        KTEST_EXPECT_EQ(unchanged, base.size());
        size_t none = 0;
        PhysRangeSet<4>{}.for_each_difference(cut, [&](const phys_range&) { ++none; });
        KTEST_EXPECT_EQ(none, size_t{0});

        // page_aligned_cover: zero-size, aligned, unaligned, saturating top, and
        // degenerate {UINT64_MAX, nonzero} saturated-to-empty range.
        KTEST_EXPECT_EQ(page_aligned_cover(paddr(0x1234), 0), (phys_range{paddr(0x1000), 0}));
        KTEST_EXPECT_EQ(page_aligned_cover(paddr(UINT64_MAX), 1),
                        (phys_range{align_down(paddr(UINT64_MAX)), 0}));
        KTEST_EXPECT_EQ(page_aligned_cover(paddr(0x2000), 0x3000),
                        (phys_range{paddr(0x2000), 0x3000}));
        KTEST_EXPECT_EQ(page_aligned_cover(paddr(0x2100), 0x1000),
                        (phys_range{paddr(0x2000), 0x2000}));
        const phys_range top = page_aligned_cover(paddr(UINT64_MAX - 0x200), 0x1000);
        KTEST_EXPECT_EQ(top.base, paddr(UINT64_MAX & ~riscv::PGOFFSET_MASK));
        KTEST_EXPECT_EQ(range_end(top.base, top.size), paddr(UINT64_MAX));

        // Direct-map exclusion scenario: subtract page 0 and unaligned no-map from
        // usable U reserved (with RAM starting at 0x0).
        PhysRangeSet<4> raw{};
        KTEST_ASSERT(raw.insert(paddr(0x0000), 0x10000));
        KTEST_ASSERT(raw.insert(paddr(0x4100), 0x0800));
        PhysRangeSet<4> excl{};
        KTEST_ASSERT(excl.insert(paddr(0), riscv::PGSIZE));
        KTEST_ASSERT(excl.insert(page_aligned_cover(paddr(0x4100), 0x0800)));

        size_t final_count = 0;
        phys_range final_out[4]{};
        raw.for_each_difference(excl, [&](const phys_range& r) noexcept {
            final_out[final_count++] = r;
        });
        KTEST_ASSERT_EQ(final_count, size_t{2});
        KTEST_EXPECT_EQ(final_out[0], (phys_range{paddr(0x1000), 0x3000}));
        KTEST_EXPECT_EQ(final_out[1], (phys_range{paddr(0x5000), 0xb000}));
    }

    [[= ktest::test]] static void heap_size_classes_exhaustive() {
        KTEST_EXPECT_EQ(heap::allocation_size(0), size_t{16});
        KTEST_EXPECT_EQ(heap::class_of(0), size_t{0});

        for(size_t req = 1; req <= heap::MAX_SIZE; ++req) {
            const size_t cls = heap::class_of(req);
            KTEST_ASSERT_LT(cls, heap::CLASS_COUNT);
            const size_t slot = heap::class_size(cls);
            KTEST_EXPECT_GE(slot, req);
            KTEST_EXPECT_EQ(slot, heap::allocation_size(req));
            if(cls > 0) {
                KTEST_EXPECT_LT(heap::class_size(cls - 1), req);
            }
        }
    }

    [[= ktest::test]] static void heap_aligned_class_and_fragmentation() {
        for(size_t req = 0; req <= heap::MAX_SIZE; ++req) {
            if(req >= 33) {
                const size_t slot = heap::class_size(heap::class_of(req));
                KTEST_EXPECT_LT((slot - req) * 3, slot);
            }
            for(size_t align = 1; align <= heap::MAX_SIZE; align <<= 1) {
                const size_t cls = heap::class_of(req, align);
                KTEST_ASSERT_LT(cls, heap::CLASS_COUNT);
                const size_t slot = heap::class_size(cls);
                KTEST_EXPECT_GE(slot, req);
                KTEST_EXPECT_EQ(slot % align, size_t{0});
                for(size_t prev = 0; prev < cls; ++prev) {
                    const size_t prev_slot = heap::class_size(prev);
                    KTEST_EXPECT(prev_slot < req || prev_slot % align != 0);
                }
            }
        }
    }

    [[= ktest::test]] static void addr_formatting() {
        static_assert(formattable<Paddr>);
        static_assert(formattable<Vaddr>);

        const Paddr pa = paddr(0x8020'0000ull);
        const Vaddr va = vaddr(0xffff'ffc0'0000'1000ull);

        char buf[128]{};
        const size_t n =
            format_to(std::span<char>{buf}, "{}|{:#x}|{:018X}|{:d}|{}", pa, pa, pa, paddr(42), va);
        KTEST_EXPECT_EQ(std::string_view(buf, n),
                        "0x0000000080200000|0x80200000|000000000080200000|42|0xffffffc000001000");

        constexpr auto built = format_staticstr("pa={} va={:#x}", paddr(0x1000), vaddr(0x2000));
        static_assert(built == "pa=0x0000000000001000 va=0x2000");
        KTEST_EXPECT_EQ(built.view(), "pa=0x0000000000001000 va=0x2000");
    }

    [[= ktest::test]] static void phymem_alloc_free() {
        constexpr size_t BATCH = 8;
        const size_t initial_free = phymem::free_pages();
        phymem::UniquePage pages[BATCH]{};
        Paddr saved[BATCH]{};

        for(size_t i = 0; i < BATCH; ++i) {
            pages[i] = phymem::alloc();
            KTEST_ASSERT(static_cast<bool>(pages[i]));
            saved[i] = pages[i].get();
            KTEST_EXPECT(is_page_aligned(saved[i]));
            for(size_t prev = 0; prev < i; ++prev) {
                KTEST_EXPECT_NE(saved[i], saved[prev]);
            }

            auto* words = to_pointer<uint64_t>(vm::k::p2v(saved[i]));
            for(size_t w = 0; w < riscv::PGSIZE / sizeof(uint64_t); ++w) {
                words[w] = (uint64_t{0xa5a5'0000u} | i) ^ w;
            }
        }

        KTEST_EXPECT_EQ(phymem::free_pages(), initial_free - BATCH);

        for(size_t i = 0; i < BATCH; ++i) {
            const auto* words = to_pointer<const uint64_t>(vm::k::p2v(saved[i]));
            KTEST_EXPECT_EQ(words[0], (uint64_t{0xa5a5'0000u} | i));
            KTEST_EXPECT_EQ(words[riscv::PGSIZE / sizeof(uint64_t) - 1],
                            (uint64_t{0xa5a5'0000u} | i) ^ (riscv::PGSIZE / sizeof(uint64_t) - 1));
        }

        for(size_t i = BATCH; i > 0; --i) {
            pages[i - 1].reset();
        }

        KTEST_EXPECT_EQ(phymem::free_pages(), initial_free);

        phymem::UniquePage reused = phymem::alloc();
        KTEST_ASSERT(static_cast<bool>(reused));
        KTEST_EXPECT(is_page_aligned(reused.get()));
        auto* reused_words = to_pointer<uint64_t>(vm::k::p2v(reused.get()));
        reused_words[0] = 0x5a5a'1234'5678'9abcu;
        KTEST_EXPECT_EQ(reused_words[0], 0x5a5a'1234'5678'9abcu);
        reused.reset();
        KTEST_EXPECT_EQ(phymem::free_pages(), initial_free);
    }

    [[= ktest::test]] static void phymem_sized_alloc() {
        const size_t initial_free = phymem::free_pages();
        constexpr size_t REQUESTS[] = {
            1,
            riscv::PGSIZE + 1,
            riscv::PGSIZE * 3,
            riscv::PGSIZE * 8,
            riscv::PGSIZE * 16,
        };
        constexpr size_t COUNT = sizeof(REQUESTS) / sizeof(REQUESTS[0]);

        phymem::UniquePage blocks[COUNT]{};
        uint64_t used_pages = 0;

        for(size_t i = 0; i < COUNT; ++i) {
            const size_t rounded = phymem::allocation_size(REQUESTS[i]);
            blocks[i] = phymem::alloc(REQUESTS[i]);
            KTEST_ASSERT(static_cast<bool>(blocks[i]));
            KTEST_EXPECT_EQ(blocks[i].size(), rounded);
            const Paddr pa = blocks[i].get();
            KTEST_EXPECT_EQ(to_uint64(pa) & (rounded - 1), uint64_t{0});

            const uint64_t pa_end = to_uint64(pa) + rounded;
            for(size_t prev = 0; prev < i; ++prev) {
                const uint64_t prev_start = to_uint64(blocks[prev].get());
                const uint64_t prev_end = prev_start + phymem::allocation_size(REQUESTS[prev]);
                KTEST_EXPECT(
                    !ranges_overlap(paddr(prev_start), paddr(prev_end), pa, paddr(pa_end)));
            }

            auto* first_word = to_pointer<uint64_t>(vm::k::p2v(pa));
            auto* last_word = to_pointer<uint64_t>(vm::k::p2v(pa + (rounded - sizeof(uint64_t))));
            *first_word = 0xb0d1'0000'0000'0000ull | i;
            *last_word = 0xb0d1'ffff'0000'0000ull | i;
            used_pages += rounded / riscv::PGSIZE;
        }

        KTEST_EXPECT_EQ(phymem::free_pages(), initial_free - used_pages);

        for(size_t i = 0; i < COUNT; ++i) {
            const Paddr pa = blocks[i].get();
            const size_t rounded = phymem::allocation_size(REQUESTS[i]);
            const auto* first_word = to_pointer<const uint64_t>(vm::k::p2v(pa));
            const auto* last_word =
                to_pointer<const uint64_t>(vm::k::p2v(pa + (rounded - sizeof(uint64_t))));
            KTEST_EXPECT_EQ(*first_word, 0xb0d1'0000'0000'0000ull | i);
            KTEST_EXPECT_EQ(*last_word, 0xb0d1'ffff'0000'0000ull | i);
        }

        // Release one block via raw phymem::free(PageBlock) and the rest via RAII.
        const phymem::PageBlock raw = blocks[3].release();
        phymem::free(raw);
        for(size_t i = 0; i < COUNT; ++i) {
            blocks[i].reset();
        }
        KTEST_EXPECT_EQ(phymem::free_pages(), initial_free);

        // Optional 2 MiB allocation check when RAM permits.
        constexpr size_t TWO_MIB = 2 * 1024 * 1024;
        phymem::UniquePage huge = phymem::alloc(TWO_MIB);
        if(huge) {
            KTEST_EXPECT_EQ(to_uint64(huge.get()) & (TWO_MIB - 1), uint64_t{0});
            huge.reset();
            KTEST_EXPECT_EQ(phymem::free_pages(), initial_free);
        }

        // Coalescing sanity: allocate, release, and re-allocate a 64 KiB block.
        constexpr size_t SIXTY_FOUR_KIB = riscv::PGSIZE * 16;
        phymem::UniquePage c0 = phymem::alloc(SIXTY_FOUR_KIB);
        KTEST_ASSERT(static_cast<bool>(c0));
        const Paddr c0_pa = c0.get();
        c0.reset();
        phymem::UniquePage c1 = phymem::alloc(SIXTY_FOUR_KIB);
        KTEST_ASSERT(static_cast<bool>(c1));
        KTEST_EXPECT_EQ(c1.get(), c0_pa);
        c1.reset();
        KTEST_EXPECT_EQ(phymem::free_pages(), initial_free);
    }

    [[= ktest::test]] static void heap_size_classes() {
        void* blocks[heap::CLASS_COUNT]{};

        for(size_t cls = 0; cls < heap::CLASS_COUNT; ++cls) {
            const size_t size = heap::class_size(cls);
            blocks[cls] = heap::alloc(size - 3);
            KTEST_ASSERT_NE(blocks[cls], nullptr);

            const Vaddr addr = vaddr(blocks[cls]);
            KTEST_EXPECT_EQ((addr - vm::k::heap_arena(cls)) % size, uint64_t{0});
            const uint64_t natural_align = size & (~size + 1);
            KTEST_EXPECT_EQ(to_uint64(addr) % natural_align, uint64_t{0});
            KTEST_EXPECT(range_contains(vm::k::heap_arena(cls), vm::k::heap_arena(cls + 1), addr));
            memset(blocks[cls], static_cast<int>(0x30 + cls), size);
        }

        for(size_t cls = 0; cls < heap::CLASS_COUNT; ++cls) {
            const size_t size = heap::class_size(cls);
            const auto* bytes = static_cast<const uint8_t*>(blocks[cls]);
            KTEST_EXPECT_EQ(bytes[0], static_cast<uint8_t>(0x30 + cls));
            KTEST_EXPECT_EQ(bytes[size - 1], static_cast<uint8_t>(0x30 + cls));
            heap::free(blocks[cls]);
        }

        // Over-aligned allocation promotes into the smallest class divisible by align.
        void* aligned = heap::alloc(16, 256);
        KTEST_ASSERT_NE(aligned, nullptr);
        KTEST_EXPECT_EQ(reinterpret_cast<uintptr_t>(aligned) % 256, uintptr_t{0});
        KTEST_EXPECT(range_contains(vm::k::heap_arena(heap::class_of(256)),
                                    vm::k::heap_arena(heap::class_of(256) + 1),
                                    vaddr(aligned)));
        heap::free(aligned);

        void* aligned_80 = heap::alloc(80, 64);
        KTEST_ASSERT_NE(aligned_80, nullptr);
        KTEST_EXPECT_EQ(reinterpret_cast<uintptr_t>(aligned_80) % 64, uintptr_t{0});
        KTEST_EXPECT(range_contains(vm::k::heap_arena(heap::class_of(128)),
                                    vm::k::heap_arena(heap::class_of(128) + 1),
                                    vaddr(aligned_80)));
        heap::free(aligned_80);

        void* aligned_260 = heap::alloc(260, 128);
        KTEST_ASSERT_NE(aligned_260, nullptr);
        KTEST_EXPECT_EQ(reinterpret_cast<uintptr_t>(aligned_260) % 128, uintptr_t{0});
        KTEST_EXPECT(range_contains(vm::k::heap_arena(heap::class_of(384)),
                                    vm::k::heap_arena(heap::class_of(384) + 1),
                                    vaddr(aligned_260)));
        heap::free(aligned_260);

        // Cross-page contiguous carving for a non-power-of-two class (768 B):
        // 11 objects guarantee the LIFO free list hands out the slot spanning the
        // first 4 KiB boundary ([3840, 4608)).
        constexpr size_t CROSS_CLASS_SIZE = 768;
        constexpr size_t CROSS_COUNT = 11;
        const size_t cross_cls = heap::class_of(CROSS_CLASS_SIZE);
        void* cross_blocks[CROSS_COUNT]{};
        bool saw_cross_page = false;
        for(size_t i = 0; i < CROSS_COUNT; ++i) {
            cross_blocks[i] = heap::alloc(CROSS_CLASS_SIZE);
            KTEST_ASSERT_NE(cross_blocks[i], nullptr);
            const Vaddr addr = vaddr(cross_blocks[i]);
            KTEST_EXPECT(range_contains(vm::k::heap_arena(cross_cls),
                                        vm::k::heap_arena(cross_cls + 1),
                                        addr));
            KTEST_EXPECT_EQ((addr - vm::k::heap_arena(cross_cls)) % CROSS_CLASS_SIZE, uint64_t{0});
            if((to_uint64(addr) & riscv::PGOFFSET_MASK) + CROSS_CLASS_SIZE > riscv::PGSIZE) {
                saw_cross_page = true;
            }
            memset(cross_blocks[i], static_cast<int>(0xa0 + i), CROSS_CLASS_SIZE);
        }
        KTEST_EXPECT(saw_cross_page);
        for(size_t i = 0; i < CROSS_COUNT; ++i) {
            const auto* bytes = static_cast<const uint8_t*>(cross_blocks[i]);
            const uint8_t expected = static_cast<uint8_t>(0xa0 + i);
            for(size_t off = 0; off < CROSS_CLASS_SIZE; ++off) {
                KTEST_EXPECT_EQ(bytes[off], expected);
            }
            heap::free(cross_blocks[i]);
        }

        heap::free(nullptr);

        auto* boxed = new uint64_t{0xdead'beef'cafe'babeull};
        KTEST_ASSERT_NE(boxed, nullptr);
        KTEST_EXPECT_EQ(*boxed, 0xdead'beef'cafe'babeull);
        delete boxed;
    }

    [[= ktest::test]] static void kstack_slots_and_pagetable() {
        vm::k::UniqueStack first = vm::k::alloc_stack();
        vm::k::UniqueStack second = vm::k::alloc_stack();
        KTEST_ASSERT(static_cast<bool>(first));
        KTEST_ASSERT(static_cast<bool>(second));
        KTEST_EXPECT_NE(first.get(), second.get());
        KTEST_EXPECT(range_contains(vm::k::STACK_WINDOW_BASE, vm::k::STACK_TOP, first.get()));
        KTEST_EXPECT(range_contains(vm::k::STACK_WINDOW_BASE, vm::k::STACK_TOP, second.get()));

        // Distinct slots stay separated by at least STACK_SLOT_SIZE (stack + guard).
        const uint64_t distance = first.get() > second.get() ? (first.get() - second.get())
                                                             : (second.get() - first.get());
        KTEST_EXPECT_GE(distance, vm::k::STACK_SLOT_SIZE);

        auto* first_words = to_pointer<uint64_t>(first.get());
        auto* second_words = to_pointer<uint64_t>(second.get());
        first_words[0] = 0x1111'2222'3333'4444ull;
        second_words[vm::k::STACK_SIZE / sizeof(uint64_t) - 1] = 0x5555'6666'7777'8888ull;
        KTEST_EXPECT_EQ(first_words[0], 0x1111'2222'3333'4444ull);
        KTEST_EXPECT_EQ(second_words[vm::k::STACK_SIZE / sizeof(uint64_t) - 1],
                        0x5555'6666'7777'8888ull);

        const Vaddr second_base = second.get();
        first.reset();
        second.reset();

        // Freed slots recycle in LIFO order without unmapping.
        vm::k::UniqueStack reused = vm::k::alloc_stack();
        KTEST_ASSERT(static_cast<bool>(reused));
        KTEST_EXPECT_EQ(reused.get(), second_base);
        reused.reset();

        // Process page tables clone frozen kernel root entries (direct map 0..127,
        // heap 256, and shared root-508 kstack) while leaving user entries
        // 128..255 private and zero-initialized.
        vm::UniquePageTable proc_pt = vm::create_process_pagetable();
        KTEST_ASSERT(static_cast<bool>(proc_pt));
        KTEST_EXPECT_NE(proc_pt.get(), vm::k::pagetable());
        const auto* kernel_root =
            to_pointer<const riscv::PageTable>(vm::k::p2v(vm::k::pagetable()));
        const auto* proc_root = to_pointer<const riscv::PageTable>(vm::k::p2v(proc_pt.get()));
        KTEST_EXPECT_EQ((*proc_root)[2], (*kernel_root)[2]);
        KTEST_EXPECT_EQ((*proc_root)[128], uint64_t{0});
        KTEST_EXPECT_EQ((*proc_root)[255], uint64_t{0});
        KTEST_EXPECT_EQ((*proc_root)[256], (*kernel_root)[256]);
        KTEST_EXPECT_EQ((*proc_root)[257], uint64_t{0});
        KTEST_EXPECT_EQ((*proc_root)[508], (*kernel_root)[508]);
        KTEST_EXPECT_NE((*proc_root)[508] & riscv::PTE_V, uint64_t{0});
    }

    [[= ktest::test]] static void unique_ptr_and_resource() {
        UniquePtr<uint64_t> single = make_unique<uint64_t>(0x1234'5678'9abc'def0ull);
        KTEST_ASSERT(static_cast<bool>(single));
        KTEST_EXPECT_EQ(*single, 0x1234'5678'9abc'def0ull);

        UniquePtr<uint64_t> nothrow_obj = try_make_unique<uint64_t>(0xfeed'faceull);
        KTEST_ASSERT(static_cast<bool>(nothrow_obj));
        KTEST_EXPECT_EQ(*nothrow_obj, 0xfeed'faceull);

        UniquePtr<uint64_t[]> arr = make_unique<uint64_t[]>(4);
        KTEST_ASSERT(static_cast<bool>(arr));
        KTEST_EXPECT_EQ(arr[0], uint64_t{0});
        arr[3] = 0x55aaull;
        KTEST_EXPECT_EQ(arr[3], uint64_t{0x55aaull});

        phymem::UniquePage page = phymem::alloc();
        KTEST_ASSERT(static_cast<bool>(page));
        KTEST_EXPECT(is_page_aligned(page.get()));

        uint32_t cleanup_calls = 0;
        {
            auto guard = make_unique_resource<NO_SENTINEL>(uint32_t{7}, [&](uint32_t) noexcept {
                ++cleanup_calls;
            });
            KTEST_EXPECT(static_cast<bool>(guard));
            KTEST_EXPECT_EQ(guard.get(), uint32_t{7});
        }
        KTEST_EXPECT_EQ(cleanup_calls, uint32_t{1});
    }

    [[= ktest::test]] static void user_memory_copy() {
        vm::UniquePageTable pt = vm::create_process_pagetable();
        KTEST_ASSERT(static_cast<bool>(pt));

        phymem::UniquePage rw_page0 = phymem::alloc();
        phymem::UniquePage rw_page1 = phymem::alloc();
        phymem::UniquePage ro_page = phymem::alloc();
        KTEST_ASSERT(static_cast<bool>(rw_page0));
        KTEST_ASSERT(static_cast<bool>(rw_page1));
        KTEST_ASSERT(static_cast<bool>(ro_page));
        memset(to_pointer<void>(vm::k::p2v(rw_page0.get())), 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(rw_page1.get())), 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(ro_page.get())), 0x5a, riscv::PGSIZE);

        const Vaddr base_va = vm::u::BASE + 0x10000;
        const Vaddr ro_va = vm::u::BASE + 0x20000;
        KTEST_ASSERT(
            vm::u::map(pt.get(), base_va, std::move(rw_page0), riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(),
                                base_va + riscv::PGSIZE,
                                std::move(rw_page1),
                                riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(), ro_va, std::move(ro_page), riscv::PTE_R));

        // Cross-page copy_to_user and copy_from_user.
        char src[32]{};
        for(size_t i = 0; i < sizeof(src); ++i) {
            src[i] = static_cast<char>('A' + (i % 26));
        }
        const Vaddr cross_va = base_va + riscv::PGSIZE - 12;
        KTEST_EXPECT(vm::copy_to_user(pt.get(), cross_va, src, sizeof(src)));

        char dst[32]{};
        KTEST_EXPECT(vm::copy_from_user(pt.get(), dst, cross_va, sizeof(dst)));
        KTEST_EXPECT_BYTES_EQ(src, dst);

        // Read-only user page allows copy_from_user but rejects copy_to_user.
        char ro_buf[8]{};
        KTEST_EXPECT(vm::copy_from_user(pt.get(), ro_buf, ro_va, sizeof(ro_buf)));
        KTEST_EXPECT_EQ(ro_buf[0], static_cast<char>(0x5a));
        KTEST_EXPECT(!vm::copy_to_user(pt.get(), ro_va, src, sizeof(ro_buf)));

        // Unmapped, kernel direct-map, high-half, and overflowing ranges are rejected.
        KTEST_EXPECT(!vm::copy_from_user(pt.get(), dst, vm::u::BASE + 0x30000, 8));
        KTEST_EXPECT(!vm::copy_from_user(pt.get(), dst, vaddr(0x8000'0000ull), 8));
        KTEST_EXPECT(!vm::copy_from_user(pt.get(), dst, vm::k::HEAP_BASE, 8));
        KTEST_EXPECT(!vm::copy_to_user(pt.get(), vaddr(UINT64_MAX - 4), src, 16));

        // Teardown frees all user leaf pages and private page-table levels cleanly.
        vm::u::destroy_mappings(pt.get());
        KTEST_EXPECT(!vm::u::translate(pt.get(), base_va, riscv::PTE_R).has_value());
    }

    [[= ktest::test]] static void kernel_translate() {
        // Direct-map sections enforce W^X permissions.
        static uint64_t s_data_var = 0x1234'5678ull;
        const Vaddr data_va = vaddr(&s_data_var) + 3;
        const auto data_tr = vm::k::translate(data_va, riscv::PTE_R | riscv::PTE_W);
        KTEST_ASSERT_OK(data_tr);
        KTEST_EXPECT_EQ(data_tr->pa, vm::k::v2p(data_va));
        KTEST_EXPECT_EQ(data_tr->perm & (riscv::PTE_R | riscv::PTE_W), riscv::PTE_R | riscv::PTE_W);
        KTEST_EXPECT_EQ(data_tr->perm & riscv::PTE_X, uint64_t{0});

        if(linker::RODATA.size() != 0) {
            const Vaddr rodata_va = vaddr(linker::RODATA.start);
            KTEST_EXPECT_OK(vm::k::translate(rodata_va, riscv::PTE_R));
            KTEST_EXPECT(!vm::k::translate(rodata_va, riscv::PTE_R | riscv::PTE_W).has_value());
        }

        const Vaddr text_va = vaddr(linker::TEXT.start);
        KTEST_EXPECT_OK(vm::k::translate(text_va, riscv::PTE_R | riscv::PTE_X));
        KTEST_EXPECT(!vm::k::translate(text_va, riscv::PTE_R | riscv::PTE_W).has_value());

        // Direct map uses superpages (2 MiB / 1 GiB) with minimal page tables.
        const vm::map_stats& stats = vm::k::direct_map_stats();
        KTEST_EXPECT(stats.leaf_2m > 0 || stats.leaf_1g > 0);
        KTEST_EXPECT_GT(stats.tables_allocated, size_t{0});

        // Translating a RAM page in the direct map past the first 2 MiB reports a
        // superpage leaf and accurate remaining byte count.
        const phymem::UniquePage probe = phymem::alloc(riscv::sv39::PGSIZE_2M);
        if(probe) {
            const Vaddr probe_va = vm::k::p2v(probe.get()) + 0x123;
            const auto probe_tr = vm::k::translate(probe_va, riscv::PTE_R | riscv::PTE_W);
            KTEST_ASSERT_OK(probe_tr);
            KTEST_EXPECT_EQ(probe_tr->pa, probe.get() + 0x123);
            KTEST_EXPECT_GE(probe_tr->page_size, riscv::sv39::PGSIZE_2M);
            KTEST_EXPECT_EQ(probe_tr->remaining(),
                            probe_tr->page_size -
                                (to_uint64(probe_tr->pa) & (probe_tr->page_size - 1)));
        }

        // High-half heap allocations preserve byte offset and allow R|W.
        auto* heap_obj = static_cast<uint8_t*>(heap::alloc(128));
        KTEST_ASSERT_NE(heap_obj, nullptr);
        const Vaddr heap_va = vaddr(heap_obj + 17);
        const auto heap_tr = vm::k::translate(heap_va, riscv::PTE_R | riscv::PTE_W);
        KTEST_ASSERT_OK(heap_tr);
        KTEST_EXPECT_EQ(heap_tr->page_size, riscv::PGSIZE);
        KTEST_EXPECT_EQ(to_uint64(heap_tr->pa) & riscv::PGOFFSET_MASK,
                        to_uint64(heap_va) & riscv::PGOFFSET_MASK);
        heap::free(heap_obj);

        // Current thread kernel stack variable translates as R|W; guard page fails.
        volatile uint64_t stack_local = 42;
        const Vaddr stack_va = vaddr(const_cast<const uint64_t*>(&stack_local));
        KTEST_EXPECT(range_contains(vm::k::STACK_WINDOW_BASE, vm::k::STACK_TOP, stack_va));
        KTEST_EXPECT_OK(vm::k::translate(stack_va, riscv::PTE_R | riscv::PTE_W));

        const uint64_t offset_from_top = vm::k::STACK_TOP - stack_va;
        const uint64_t slot_index = offset_from_top / vm::k::STACK_SLOT_SIZE;
        const Vaddr guard_va = vm::k::stack_slot_base(slot_index) - riscv::PGSIZE;
        KTEST_EXPECT(!vm::k::translate(guard_va, riscv::PTE_R).has_value());

        // Null page, user addresses, and non-canonical Sv39 addresses are rejected.
        KTEST_EXPECT(!vm::k::translate(vaddr(uint64_t{0}), riscv::PTE_R).has_value());
        KTEST_EXPECT(
            !vm::k::translate(vaddr(uint64_t{0}), riscv::PTE_R | riscv::PTE_W).has_value());
        KTEST_EXPECT(!vm::k::translate(vm::u::BASE, riscv::PTE_R).has_value());
        KTEST_EXPECT(!vm::k::translate(vaddr(0x0000'8000'0000'0000ull), riscv::PTE_R).has_value());
    }

    [[= ktest::smp]] static void smp_allocators() {
        constexpr size_t ITERATIONS = 32;
        const uint64_t self = cpuid();

        for(size_t iter = 0; iter < ITERATIONS; ++iter) {
            const phymem::UniquePage page = phymem::alloc();
            KTEST_ASSERT(static_cast<bool>(page));
            auto* page_words = to_pointer<uint64_t>(vm::k::p2v(page.get()));
            const uint64_t tag = (self << 32) | iter | 0x5500'0000'0000'0000ull;
            page_words[0] = tag;
            page_words[511] = ~tag;

            const size_t size = heap::class_size((iter + self) % heap::CLASS_COUNT);
            auto* obj = static_cast<uint64_t*>(heap::alloc(size));
            KTEST_ASSERT_NE(obj, nullptr);
            obj[0] = tag ^ 0x1234'5678ull;
            obj[size / sizeof(uint64_t) - 1] = ~(tag ^ 0x1234'5678ull);

            const auto direct_tr =
                vm::k::translate(vm::k::p2v(page.get()), riscv::PTE_R | riscv::PTE_W);
            KTEST_ASSERT_OK(direct_tr);
            KTEST_EXPECT_EQ(direct_tr->pa, page.get());

            KTEST_EXPECT_EQ(page_words[0], tag);
            KTEST_EXPECT_EQ(page_words[511], ~tag);
            KTEST_EXPECT_EQ(obj[0], tag ^ 0x1234'5678ull);
            KTEST_EXPECT_EQ(obj[size / sizeof(uint64_t) - 1], ~(tag ^ 0x1234'5678ull));

            heap::free(obj);
        }

        // Concurrent kernel-stack slot allocation, translation, and recycle.
        vm::k::UniqueStack slot = vm::k::alloc_stack();
        KTEST_ASSERT(static_cast<bool>(slot));
        const auto slot_tr = vm::k::translate(slot.get(), riscv::PTE_R | riscv::PTE_W);
        KTEST_ASSERT_OK(slot_tr);
        auto* slot_words = to_pointer<uint64_t>(slot.get());
        slot_words[0] = 0xcafe'0000'0000'0000ull | self;
        KTEST_EXPECT_EQ(slot_words[0], 0xcafe'0000'0000'0000ull | self);
    }
};

KTEST_SUITE(MmSuite);

}  // namespace
