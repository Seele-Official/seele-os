#include <cstddef>
#include <cstdint>
#include <string.h>

#include "arch/riscv.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/sv39.h"
#include "mm/vm.h"
#include "test/ktest.h"

namespace {

using namespace vm::detail;
using riscv::PGSIZE;
using riscv::sv39::PGSIZE_1G;
using riscv::sv39::PGSIZE_2M;

struct MockTablePool {
    static constexpr uint64_t BASE_PA = 0x8000'0000ull;

    static inline MockTablePool* s_active = nullptr;

    MockTablePool* prev = nullptr;
    phymem::UniquePage pages{};
    Vaddr base_va = vaddr(uint64_t{0});
    size_t capacity = 0;
    size_t used = 0;

    explicit MockTablePool(size_t max_tables = 32) noexcept :
        prev(s_active), pages(phymem::alloc(max_tables * PGSIZE)),
        capacity(this->pages ? max_tables : 0) {
        if(this->pages) {
            this->base_va = vm::k::p2v(this->pages.get());
            memset(to_pointer<void>(this->base_va), 0, max_tables * PGSIZE);
        }
        s_active = this;
    }

    ~MockTablePool() noexcept {
        s_active = this->prev;
    }

    MockTablePool(const MockTablePool&) = delete;
    MockTablePool& operator= (const MockTablePool&) = delete;
    MockTablePool(MockTablePool&&) = delete;
    MockTablePool& operator= (MockTablePool&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return static_cast<bool>(this->pages);
    }

    [[nodiscard]] static riscv::PageTable* alloc_table() noexcept {
        MockTablePool* self = s_active;
        if(self == nullptr || !self->pages || self->used >= self->capacity) {
            return nullptr;
        }
        void* ptr = to_pointer<void>(self->base_va + self->used * PGSIZE);
        memset(ptr, 0, PGSIZE);
        ++self->used;
        return static_cast<riscv::PageTable*>(ptr);
    }

    [[nodiscard]] static riscv::PageTable* pa_to_table(Paddr pa) noexcept {
        MockTablePool* self = s_active;
        KTEST_EXPECT_NE(self, nullptr);
        if(self == nullptr) {
            return nullptr;
        }
        const uint64_t raw = to_uint64(pa);
        KTEST_EXPECT_GE(raw, BASE_PA);
        if(raw < BASE_PA) {
            return nullptr;
        }
        const uint64_t off = raw - BASE_PA;
        KTEST_EXPECT_LT(off, self->capacity * PGSIZE);
        if(off >= self->capacity * PGSIZE) {
            return nullptr;
        }
        KTEST_EXPECT_EQ(off & riscv::PGOFFSET_MASK, 0);
        return to_pointer<riscv::PageTable>(self->base_va + off);
    }

    [[nodiscard]] static Paddr table_to_pa(const riscv::PageTable* table) noexcept {
        MockTablePool* self = s_active;
        KTEST_EXPECT_NE(self, nullptr);
        if(self == nullptr) {
            return null_paddr();
        }
        const uint64_t diff = vaddr(table) - self->base_va;
        return paddr(BASE_PA + diff);
    }
};

static_assert(page_table_reader<MockTablePool>);
static_assert(page_table_ops<MockTablePool>);

struct[[= ktest::suite{"sv39"}]] Sv39Suite {
    [[= ktest::test]] static void helpers_and_encoding() {
        KTEST_EXPECT_EQ(level_page_size(PageLevel::L0), PGSIZE);
        KTEST_EXPECT_EQ(level_page_size(PageLevel::L1), PGSIZE_2M);
        KTEST_EXPECT_EQ(level_page_size(PageLevel::L2), PGSIZE_1G);

        KTEST_EXPECT(is_canonical(vaddr(uint64_t{0})));
        KTEST_EXPECT(is_canonical(vaddr(0x0000'003f'ffff'ffffull)));
        KTEST_EXPECT(!is_canonical(vaddr(0x0000'0040'0000'0000ull)));
        KTEST_EXPECT(!is_canonical(vaddr(0xffff'ffbf'ffff'ffffull)));
        KTEST_EXPECT(is_canonical(vaddr(0xffff'ffc0'0000'0000ull)));
        KTEST_EXPECT(is_canonical(vaddr(0xffff'ffff'ffff'ffffull)));

        const Vaddr sample = vaddr(0xffff'ffff'0020'1000ull);
        KTEST_EXPECT_EQ(vpn<2>(sample), 508);
        KTEST_EXPECT_EQ(vpn<1>(sample), 1);
        KTEST_EXPECT_EQ(vpn<0>(sample), 1);
        KTEST_EXPECT_EQ(vpn(sample, PageLevel::L2), 508);
        KTEST_EXPECT_EQ(vpn(sample, PageLevel::L1), 1);
        KTEST_EXPECT_EQ(vpn(sample, PageLevel::L0), 1);

        const Paddr pa = paddr(0x0000'0000'8020'3000ull);
        const riscv::PageTableEntry pte =
            pa_to_pte(pa) | riscv::PTE_V | riscv::PTE_R | riscv::PTE_W;
        KTEST_EXPECT_EQ(pte_to_pa(pte | (uint64_t{1} << 63)), pa);
        KTEST_EXPECT(is_valid(pte));
        KTEST_EXPECT(is_leaf(pte));
        KTEST_EXPECT(!is_table(pte));
        KTEST_EXPECT(is_table(pa_to_pte(pa) | riscv::PTE_V));

        KTEST_EXPECT(valid_leaf_perm(riscv::PTE_R));
        KTEST_EXPECT(valid_leaf_perm(riscv::PTE_R | riscv::PTE_W));
        KTEST_EXPECT(valid_leaf_perm(riscv::PTE_R | riscv::PTE_X | riscv::PTE_U));
        KTEST_EXPECT(!valid_leaf_perm(0));
        KTEST_EXPECT(!valid_leaf_perm(riscv::PTE_W));
        KTEST_EXPECT(!valid_leaf_perm(riscv::PTE_R | (uint64_t{1} << 5)));

        const Translation tr_2m{.pa = paddr(0x8020'1234ull), .page_size = PGSIZE_2M, .perm = 0};
        KTEST_EXPECT_EQ(tr_2m.remaining(), PGSIZE_2M - 0x1234ull);
        const Translation tr_1g{.pa = paddr(0x8000'0001ull), .page_size = PGSIZE_1G, .perm = 0};
        KTEST_EXPECT_EQ(tr_1g.remaining(), PGSIZE_1G - 1ull);
    }

    [[= ktest::test]] static void map_and_translate_superpages() {
        MockTablePool pool{32};
        KTEST_ASSERT(pool.valid());
        riscv::PageTable* root = pool.alloc_table();
        KTEST_ASSERT_NE(root, nullptr);

        // Map [0x8000'0000 - 4 KiB, 0x8000'0000 + 1 GiB + 2 MiB + 4 KiB):
        //   leading 1 * 4 KiB (0x7fff'f000)
        //   1 * 1 GiB (0x8000'0000..0xc000'0000)
        //   1 * 2 MiB (0xc000'0000..0xc020'0000)
        //   trailing 1 * 4 KiB (0xc020'0000..0xc020'1000)
        const Paddr start = paddr(0x8000'0000ull - PGSIZE);
        const uint64_t total_size = PGSIZE + PGSIZE_1G + PGSIZE_2M + PGSIZE;
        map_stats stats{};
        KTEST_ASSERT(map_range<MockTablePool>(root,
                                              vaddr(to_uint64(start)),
                                              start,
                                              total_size,
                                              riscv::PTE_R | riscv::PTE_W,
                                              PageLevel::L2,
                                              &stats));

        KTEST_EXPECT_EQ(stats.leaf_1g, 1);
        KTEST_EXPECT_EQ(stats.leaf_2m, 1);
        KTEST_EXPECT_EQ(stats.leaf_4k, 2);
        // L2[1] -> L1 -> L0 for leading 4 KiB (2 tables)
        // L2[2] is a 1 GiB leaf (0 tables)
        // L2[3] -> L1 -> L0 for trailing 4 KiB (2 tables)
        KTEST_EXPECT_EQ(stats.tables_allocated, 4);

        const auto t_lead = translate<MockTablePool>(root,
                                                     vaddr(to_uint64(start) + 0x123),
                                                     riscv::PTE_R | riscv::PTE_W,
                                                     false);
        KTEST_ASSERT_OK(t_lead);
        KTEST_EXPECT_EQ(t_lead->pa, start + 0x123);
        KTEST_EXPECT_EQ(t_lead->page_size, PGSIZE);
        KTEST_EXPECT_EQ(t_lead->remaining(), PGSIZE - 0x123);

        const auto t_1g = translate<MockTablePool>(root,
                                                   vaddr(0x8000'0000ull + 0x1234'5678ull),
                                                   riscv::PTE_R,
                                                   false);
        KTEST_ASSERT_OK(t_1g);
        KTEST_EXPECT_EQ(t_1g->pa, paddr(0x8000'0000ull + 0x1234'5678ull));
        KTEST_EXPECT_EQ(t_1g->page_size, PGSIZE_1G);
        KTEST_EXPECT_EQ(t_1g->remaining(), PGSIZE_1G - 0x1234'5678ull);
        // Supervisor leaf must reject require_user=true and missing PTE_X.
        KTEST_EXPECT(
            !translate<MockTablePool>(root, vaddr(0x8000'0000ull), riscv::PTE_R, true).has_value());
        KTEST_EXPECT(!translate<MockTablePool>(root, vaddr(0x8000'0000ull), riscv::PTE_X, false)
                          .has_value());

        const auto t_2m =
            translate<MockTablePool>(root, vaddr(0xc000'0000ull + 0x5555ull), riscv::PTE_W, false);
        KTEST_ASSERT_OK(t_2m);
        KTEST_EXPECT_EQ(t_2m->pa, paddr(0xc000'0000ull + 0x5555ull));
        KTEST_EXPECT_EQ(t_2m->page_size, PGSIZE_2M);
        KTEST_EXPECT_EQ(t_2m->remaining(), PGSIZE_2M - 0x5555ull);

        const auto t_trail =
            translate<MockTablePool>(root, vaddr(0xc020'0000ull + 0xfff), riscv::PTE_R, false);
        KTEST_ASSERT_OK(t_trail);
        KTEST_EXPECT_EQ(t_trail->pa, paddr(0xc020'0000ull + 0xfff));
        KTEST_EXPECT_EQ(t_trail->page_size, PGSIZE);
        KTEST_EXPECT_EQ(t_trail->remaining(), 1);

        KTEST_EXPECT(!translate<MockTablePool>(root, vaddr(0xc020'1000ull), riscv::PTE_R, false)
                          .has_value());
        KTEST_EXPECT(
            !translate<MockTablePool>(root, vaddr(0x0000'8000'0000'0000ull), riscv::PTE_R, false)
                 .has_value());
    }

    [[= ktest::test]] static void high_half_and_user_isolation_and_oom() {
        MockTablePool pool{16};
        KTEST_ASSERT(pool.valid());
        riscv::PageTable* root = pool.alloc_table();
        KTEST_ASSERT_NE(root, nullptr);

        // High-half mapping crossing an L1 boundary with max_level=L1.
        const Vaddr high_va = vaddr(0xffff'ffc0'0020'0000ull - PGSIZE);
        const Paddr phys_base = paddr(0x8020'0000ull - PGSIZE);
        map_stats high_stats{};
        KTEST_ASSERT(map_range<MockTablePool>(root,
                                              high_va,
                                              phys_base,
                                              PGSIZE + PGSIZE_2M,
                                              riscv::PTE_R | riscv::PTE_W,
                                              PageLevel::L1,
                                              &high_stats));
        KTEST_EXPECT_EQ(high_stats.leaf_1g, 0);
        KTEST_EXPECT_EQ(high_stats.leaf_2m, 1);
        KTEST_EXPECT_EQ(high_stats.leaf_4k, 1);

        const auto high_tr = translate<MockTablePool>(root,
                                                      high_va + PGSIZE + 8,
                                                      riscv::PTE_R | riscv::PTE_W,
                                                      false);
        KTEST_ASSERT_OK(high_tr);
        KTEST_EXPECT_EQ(high_tr->pa, paddr(0x8020'0008ull));
        KTEST_EXPECT_EQ(high_tr->page_size, PGSIZE_2M);

        // User mapping requires require_user=true.
        const Vaddr user_va = vaddr(0x0000'0020'0000'0000ull);
        KTEST_ASSERT(map_range<MockTablePool>(root,
                                              user_va,
                                              paddr(0x9000'0000ull),
                                              PGSIZE,
                                              riscv::PTE_R | riscv::PTE_U,
                                              PageLevel::L0));
        KTEST_EXPECT(!translate<MockTablePool>(root, user_va, riscv::PTE_R, false).has_value());
        const auto user_tr = translate<MockTablePool>(root, user_va, riscv::PTE_R, true);
        KTEST_ASSERT_OK(user_tr);
        KTEST_EXPECT_EQ(user_tr->perm, riscv::PTE_R | riscv::PTE_U);

        // OOM during intermediate table allocation returns false cleanly.
        MockTablePool tiny_pool{2};
        KTEST_ASSERT(tiny_pool.valid());
        riscv::PageTable* tiny_root = tiny_pool.alloc_table();
        KTEST_ASSERT_NE(tiny_root, nullptr);
        KTEST_EXPECT(!map_range<MockTablePool>(tiny_root,
                                               vaddr(0x1000'0000ull),
                                               paddr(0x1000'0000ull),
                                               PGSIZE,
                                               riscv::PTE_R | riscv::PTE_W,
                                               PageLevel::L0));
    }

    [[= ktest::test]] static void death_checks() {
        // Construct MockTablePool outside KTEST_EXPECT_PANIC so its UniquePage
        // destructor is never bypassed by ktest_longjmp.

        // Double mapping at L0.
        {
            MockTablePool pool{8};
            KTEST_ASSERT(pool.valid());
            riscv::PageTable* root = pool.alloc_table();
            KTEST_ASSERT_NE(root, nullptr);
            KTEST_ASSERT(map_range<MockTablePool>(root,
                                                  vaddr(0x10000),
                                                  paddr(0x10000),
                                                  PGSIZE,
                                                  riscv::PTE_R,
                                                  PageLevel::L0));
            KTEST_EXPECT_PANIC((void)map_range<MockTablePool>(root,
                                                              vaddr(0x10000),
                                                              paddr(0x20000),
                                                              PGSIZE,
                                                              riscv::PTE_R,
                                                              PageLevel::L0),
                               "already mapped");
        }

        // Overlapping a 2 MiB superpage with a 4 KiB mapping.
        {
            MockTablePool pool{8};
            KTEST_ASSERT(pool.valid());
            riscv::PageTable* root = pool.alloc_table();
            KTEST_ASSERT_NE(root, nullptr);
            KTEST_ASSERT(map_range<MockTablePool>(root,
                                                  vaddr(0x8000'0000ull),
                                                  paddr(0x8000'0000ull),
                                                  PGSIZE_2M,
                                                  riscv::PTE_R | riscv::PTE_W,
                                                  PageLevel::L1));
            KTEST_EXPECT_PANIC((void)map_range<MockTablePool>(root,
                                                              vaddr(0x8000'1000ull),
                                                              paddr(0x8000'1000ull),
                                                              PGSIZE,
                                                              riscv::PTE_R | riscv::PTE_W,
                                                              PageLevel::L0),
                               "superpage conflict");
        }

        // Invalid permission (W without R).
        {
            MockTablePool pool{8};
            KTEST_ASSERT(pool.valid());
            riscv::PageTable* root = pool.alloc_table();
            KTEST_ASSERT_NE(root, nullptr);
            KTEST_EXPECT_PANIC((void)map_range<MockTablePool>(root,
                                                              vaddr(0x10000),
                                                              paddr(0x10000),
                                                              PGSIZE,
                                                              riscv::PTE_W,
                                                              PageLevel::L0),
                               "invalid leaf permission");
        }

        // Misaligned range.
        {
            MockTablePool pool{8};
            KTEST_ASSERT(pool.valid());
            riscv::PageTable* root = pool.alloc_table();
            KTEST_ASSERT_NE(root, nullptr);
            KTEST_EXPECT_PANIC((void)map_range<MockTablePool>(root,
                                                              vaddr(0x10001),
                                                              paddr(0x10000),
                                                              PGSIZE,
                                                              riscv::PTE_R,
                                                              PageLevel::L0),
                               "not page aligned");
        }
    }
};

KTEST_SUITE(Sv39Suite);

}  // namespace
