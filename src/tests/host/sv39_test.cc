#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "arch/riscv.h"
#include "mm/addr.h"
#include "mm/sv39.h"
#include <gtest/gtest.h>

namespace {

using namespace vm::detail;
using riscv::PGSIZE;
using riscv::sv39::PGSIZE_1G;
using riscv::sv39::PGSIZE_2M;

struct MockTablePool {
    static constexpr uint64_t BASE_PA = 0x8000'0000ull;

    static inline MockTablePool* s_active = nullptr;

    MockTablePool* prev = nullptr;
    std::vector<std::byte> storage{};
    std::byte* base_ptr = nullptr;
    size_t capacity = 0;
    size_t used = 0;
    size_t limit = 0;

    explicit MockTablePool(size_t max_tables = 64) :
        prev(s_active), capacity(max_tables), limit(max_tables) {
        storage.resize((max_tables + 1) * PGSIZE, std::byte{0});
        uintptr_t addr = reinterpret_cast<uintptr_t>(storage.data());
        addr = (addr + riscv::PGOFFSET_MASK) & ~riscv::PGOFFSET_MASK;
        base_ptr = reinterpret_cast<std::byte*>(addr);
        s_active = this;
    }

    ~MockTablePool() {
        s_active = prev;
    }

    MockTablePool(const MockTablePool&) = delete;
    MockTablePool& operator= (const MockTablePool&) = delete;
    MockTablePool(MockTablePool&&) = delete;
    MockTablePool& operator= (MockTablePool&&) = delete;

    [[nodiscard]] static riscv::PageTable* alloc_table() noexcept {
        MockTablePool* self = s_active;
        if(self == nullptr || self->used >= self->limit || self->used >= self->capacity) {
            return nullptr;
        }
        std::byte* ptr = self->base_ptr + self->used * PGSIZE;
        // Pre-fill via caller assumption: newly allocated tables are zeroed.
        std::memset(ptr, 0, PGSIZE);
        ++self->used;
        return reinterpret_cast<riscv::PageTable*>(ptr);
    }

    [[nodiscard]] static riscv::PageTable* pa_to_table(Paddr pa) noexcept {
        MockTablePool* self = s_active;
        EXPECT_NE(self, nullptr);
        const uint64_t raw = to_uint64(pa);
        EXPECT_GE(raw, BASE_PA);
        const uint64_t off = raw - BASE_PA;
        EXPECT_LT(off, self->capacity * PGSIZE);
        EXPECT_EQ(off & riscv::PGOFFSET_MASK, uint64_t{0});
        return reinterpret_cast<riscv::PageTable*>(self->base_ptr + off);
    }

    [[nodiscard]] static Paddr table_to_pa(const riscv::PageTable* table) noexcept {
        MockTablePool* self = s_active;
        EXPECT_NE(self, nullptr);
        const uintptr_t diff =
            reinterpret_cast<uintptr_t>(table) - reinterpret_cast<uintptr_t>(self->base_ptr);
        return paddr(BASE_PA + diff);
    }
};

static_assert(page_table_reader<MockTablePool>);
static_assert(page_table_ops<MockTablePool>);

TEST(Sv39Test, HelpersAndEncoding) {
    EXPECT_EQ(level_page_size(PageLevel::L0), PGSIZE);
    EXPECT_EQ(level_page_size(PageLevel::L1), PGSIZE_2M);
    EXPECT_EQ(level_page_size(PageLevel::L2), PGSIZE_1G);

    EXPECT_TRUE(is_canonical(vaddr(uint64_t{0})));
    EXPECT_TRUE(is_canonical(vaddr(0x0000'003f'ffff'ffffull)));
    EXPECT_FALSE(is_canonical(vaddr(0x0000'0040'0000'0000ull)));
    EXPECT_FALSE(is_canonical(vaddr(0xffff'ffbf'ffff'ffffull)));
    EXPECT_TRUE(is_canonical(vaddr(0xffff'ffc0'0000'0000ull)));
    EXPECT_TRUE(is_canonical(vaddr(0xffff'ffff'ffff'ffffull)));

    const Vaddr sample = vaddr(0xffff'ffff'0020'1000ull);
    EXPECT_EQ(vpn<2>(sample), uint64_t{508});
    EXPECT_EQ(vpn<1>(sample), uint64_t{1});
    EXPECT_EQ(vpn<0>(sample), uint64_t{1});
    EXPECT_EQ(vpn(sample, PageLevel::L2), uint64_t{508});
    EXPECT_EQ(vpn(sample, PageLevel::L1), uint64_t{1});
    EXPECT_EQ(vpn(sample, PageLevel::L0), uint64_t{1});

    const Paddr pa = paddr(0x0000'0000'8020'3000ull);
    const riscv::PageTableEntry pte = pa_to_pte(pa) | riscv::PTE_V | riscv::PTE_R | riscv::PTE_W;
    EXPECT_EQ(pte_to_pa(pte | (uint64_t{1} << 63)), pa);
    EXPECT_TRUE(is_valid(pte));
    EXPECT_TRUE(is_leaf(pte));
    EXPECT_FALSE(is_table(pte));
    EXPECT_TRUE(is_table(pa_to_pte(pa) | riscv::PTE_V));

    EXPECT_TRUE(valid_leaf_perm(riscv::PTE_R));
    EXPECT_TRUE(valid_leaf_perm(riscv::PTE_R | riscv::PTE_W));
    EXPECT_TRUE(valid_leaf_perm(riscv::PTE_R | riscv::PTE_X | riscv::PTE_U));
    EXPECT_FALSE(valid_leaf_perm(0));
    EXPECT_FALSE(valid_leaf_perm(riscv::PTE_W));
    EXPECT_FALSE(valid_leaf_perm(riscv::PTE_R | (uint64_t{1} << 5)));

    const Translation tr_2m{.pa = paddr(0x8020'1234ull), .page_size = PGSIZE_2M, .perm = 0};
    EXPECT_EQ(tr_2m.remaining(), PGSIZE_2M - 0x1234ull);
    const Translation tr_1g{.pa = paddr(0x8000'0001ull), .page_size = PGSIZE_1G, .perm = 0};
    EXPECT_EQ(tr_1g.remaining(), PGSIZE_1G - 1ull);
}

TEST(Sv39Test, MapAndTranslateSuperpages) {
    MockTablePool pool{32};
    riscv::PageTable* root = pool.alloc_table();
    ASSERT_NE(root, nullptr);

    // Map [0x8000'0000 - 4 KiB, 0x8000'0000 + 1 GiB + 2 MiB + 4 KiB):
    //   leading 1 * 4 KiB (0x7fff'f000)
    //   1 * 1 GiB (0x8000'0000..0xc000'0000)
    //   1 * 2 MiB (0xc000'0000..0xc020'0000)
    //   trailing 1 * 4 KiB (0xc020'0000..0xc020'1000)
    const Paddr start = paddr(0x8000'0000ull - PGSIZE);
    const uint64_t total_size = PGSIZE + PGSIZE_1G + PGSIZE_2M + PGSIZE;
    map_stats stats{};
    ASSERT_TRUE(map_range<MockTablePool>(root,
                                         vaddr(to_uint64(start)),
                                         start,
                                         total_size,
                                         riscv::PTE_R | riscv::PTE_W,
                                         PageLevel::L2,
                                         &stats));

    EXPECT_EQ(stats.leaf_1g, size_t{1});
    EXPECT_EQ(stats.leaf_2m, size_t{1});
    EXPECT_EQ(stats.leaf_4k, size_t{2});
    // L2[1] -> L1 -> L0 for leading 4 KiB (2 tables)
    // L2[2] is a 1 GiB leaf (0 tables)
    // L2[3] -> L1 -> L0 for trailing 4 KiB (2 tables)
    EXPECT_EQ(stats.tables_allocated, size_t{4});

    const auto t_lead = translate<MockTablePool>(root,
                                                 vaddr(to_uint64(start) + 0x123),
                                                 riscv::PTE_R | riscv::PTE_W,
                                                 false);
    ASSERT_TRUE(t_lead.has_value());
    EXPECT_EQ(t_lead->pa, start + 0x123);
    EXPECT_EQ(t_lead->page_size, PGSIZE);
    EXPECT_EQ(t_lead->remaining(), PGSIZE - 0x123);

    const auto t_1g =
        translate<MockTablePool>(root, vaddr(0x8000'0000ull + 0x1234'5678ull), riscv::PTE_R, false);
    ASSERT_TRUE(t_1g.has_value());
    EXPECT_EQ(t_1g->pa, paddr(0x8000'0000ull + 0x1234'5678ull));
    EXPECT_EQ(t_1g->page_size, PGSIZE_1G);
    EXPECT_EQ(t_1g->remaining(), PGSIZE_1G - 0x1234'5678ull);
    // Supervisor leaf must reject require_user=true and missing PTE_X.
    EXPECT_FALSE(
        translate<MockTablePool>(root, vaddr(0x8000'0000ull), riscv::PTE_R, true).has_value());
    EXPECT_FALSE(
        translate<MockTablePool>(root, vaddr(0x8000'0000ull), riscv::PTE_X, false).has_value());

    const auto t_2m =
        translate<MockTablePool>(root, vaddr(0xc000'0000ull + 0x5555ull), riscv::PTE_W, false);
    ASSERT_TRUE(t_2m.has_value());
    EXPECT_EQ(t_2m->pa, paddr(0xc000'0000ull + 0x5555ull));
    EXPECT_EQ(t_2m->page_size, PGSIZE_2M);
    EXPECT_EQ(t_2m->remaining(), PGSIZE_2M - 0x5555ull);

    const auto t_trail =
        translate<MockTablePool>(root, vaddr(0xc020'0000ull + 0xfff), riscv::PTE_R, false);
    ASSERT_TRUE(t_trail.has_value());
    EXPECT_EQ(t_trail->pa, paddr(0xc020'0000ull + 0xfff));
    EXPECT_EQ(t_trail->page_size, PGSIZE);
    EXPECT_EQ(t_trail->remaining(), uint64_t{1});

    EXPECT_FALSE(
        translate<MockTablePool>(root, vaddr(0xc020'1000ull), riscv::PTE_R, false).has_value());
    EXPECT_FALSE(
        translate<MockTablePool>(root, vaddr(0x0000'8000'0000'0000ull), riscv::PTE_R, false)
            .has_value());
}

TEST(Sv39Test, HighHalfAndUserIsolationAndOom) {
    MockTablePool pool{16};
    riscv::PageTable* root = pool.alloc_table();
    ASSERT_NE(root, nullptr);

    // High-half mapping crossing an L1 boundary with max_level=L1.
    const Vaddr high_va = vaddr(0xffff'ffc0'0020'0000ull - PGSIZE);
    const Paddr phys_base = paddr(0x8020'0000ull - PGSIZE);
    map_stats high_stats{};
    ASSERT_TRUE(map_range<MockTablePool>(root,
                                         high_va,
                                         phys_base,
                                         PGSIZE + PGSIZE_2M,
                                         riscv::PTE_R | riscv::PTE_W,
                                         PageLevel::L1,
                                         &high_stats));
    EXPECT_EQ(high_stats.leaf_1g, size_t{0});
    EXPECT_EQ(high_stats.leaf_2m, size_t{1});
    EXPECT_EQ(high_stats.leaf_4k, size_t{1});

    const auto high_tr =
        translate<MockTablePool>(root, high_va + PGSIZE + 8, riscv::PTE_R | riscv::PTE_W, false);
    ASSERT_TRUE(high_tr.has_value());
    EXPECT_EQ(high_tr->pa, paddr(0x8020'0008ull));
    EXPECT_EQ(high_tr->page_size, PGSIZE_2M);

    // User mapping requires require_user=true.
    const Vaddr user_va = vaddr(0x0000'0020'0000'0000ull);
    ASSERT_TRUE(map_range<MockTablePool>(root,
                                         user_va,
                                         paddr(0x9000'0000ull),
                                         PGSIZE,
                                         riscv::PTE_R | riscv::PTE_U,
                                         PageLevel::L0));
    EXPECT_FALSE(translate<MockTablePool>(root, user_va, riscv::PTE_R, false).has_value());
    const auto user_tr = translate<MockTablePool>(root, user_va, riscv::PTE_R, true);
    ASSERT_TRUE(user_tr.has_value());
    EXPECT_EQ(user_tr->perm, riscv::PTE_R | riscv::PTE_U);

    // OOM during intermediate table allocation returns false cleanly.
    MockTablePool tiny_pool{2};
    riscv::PageTable* tiny_root = tiny_pool.alloc_table();
    ASSERT_NE(tiny_root, nullptr);
    EXPECT_FALSE(map_range<MockTablePool>(tiny_root,
                                          vaddr(0x1000'0000ull),
                                          paddr(0x1000'0000ull),
                                          PGSIZE,
                                          riscv::PTE_R | riscv::PTE_W,
                                          PageLevel::L0));
}

TEST(Sv39Test, DeathChecks) {
    // Double mapping at L0.
    EXPECT_DEATH(([&] {
                     MockTablePool pool{8};
                     riscv::PageTable* root = pool.alloc_table();
                     ASSERT_TRUE(map_range<MockTablePool>(root,
                                                          vaddr(0x10000),
                                                          paddr(0x10000),
                                                          PGSIZE,
                                                          riscv::PTE_R,
                                                          PageLevel::L0));
                     (void)map_range<MockTablePool>(root,
                                                    vaddr(0x10000),
                                                    paddr(0x20000),
                                                    PGSIZE,
                                                    riscv::PTE_R,
                                                    PageLevel::L0);
                 })(),
                 "already mapped");

    // Overlapping a 2 MiB superpage with a 4 KiB mapping.
    EXPECT_DEATH(([&] {
                     MockTablePool pool{8};
                     riscv::PageTable* root = pool.alloc_table();
                     ASSERT_TRUE(map_range<MockTablePool>(root,
                                                          vaddr(0x8000'0000ull),
                                                          paddr(0x8000'0000ull),
                                                          PGSIZE_2M,
                                                          riscv::PTE_R | riscv::PTE_W,
                                                          PageLevel::L1));
                     (void)map_range<MockTablePool>(root,
                                                    vaddr(0x8000'1000ull),
                                                    paddr(0x8000'1000ull),
                                                    PGSIZE,
                                                    riscv::PTE_R | riscv::PTE_W,
                                                    PageLevel::L0);
                 })(),
                 "superpage conflict");

    // Invalid permission (W without R).
    EXPECT_DEATH(([&] {
                     MockTablePool pool{8};
                     riscv::PageTable* root = pool.alloc_table();
                     (void)map_range<MockTablePool>(root,
                                                    vaddr(0x10000),
                                                    paddr(0x10000),
                                                    PGSIZE,
                                                    riscv::PTE_W,
                                                    PageLevel::L0);
                 })(),
                 "invalid leaf permission");

    // Misaligned range.
    EXPECT_DEATH(([&] {
                     MockTablePool pool{8};
                     riscv::PageTable* root = pool.alloc_table();
                     (void)map_range<MockTablePool>(root,
                                                    vaddr(0x10001),
                                                    paddr(0x10000),
                                                    PGSIZE,
                                                    riscv::PTE_R,
                                                    PageLevel::L0);
                 })(),
                 "not page aligned");
}

}  // namespace
