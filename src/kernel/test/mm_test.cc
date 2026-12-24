#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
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
#include "util/unique_ptr.h"
#include "util/unique_resource.h"

namespace {

KTEST_CASE(mm, addr_ranges) {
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

    phys_range raw[] = {
        {paddr(0x5000), 0x1000},
        {paddr(0x1000), 0x2000},
        {paddr(0x2800), 0x1800},
        {paddr(0x4000), 0x0800},
    };
    const size_t merged = normalize_ranges(std::span{raw});
    KTEST_ASSERT_EQ(merged, size_t{2});
    KTEST_EXPECT_EQ(raw[0].base, paddr(0x1000));
    KTEST_EXPECT_EQ(raw[0].size, uint64_t{0x3800});
    KTEST_EXPECT_EQ(raw[1].base, paddr(0x5000));
    KTEST_EXPECT_EQ(raw[1].size, uint64_t{0x1000});
}

KTEST_CASE(mm, phymem_alloc_free) {
    constexpr size_t BATCH = 8;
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

    for(size_t i = 0; i < BATCH; ++i) {
        const auto* words = to_pointer<const uint64_t>(vm::k::p2v(saved[i]));
        KTEST_EXPECT_EQ(words[0], (uint64_t{0xa5a5'0000u} | i));
        KTEST_EXPECT_EQ(words[riscv::PGSIZE / sizeof(uint64_t) - 1],
                        (uint64_t{0xa5a5'0000u} | i) ^ (riscv::PGSIZE / sizeof(uint64_t) - 1));
    }

    for(size_t i = BATCH; i > 0; --i) {
        pages[i - 1].reset();
    }

    // LIFO free list returns the most recently freed page (`saved[0]`) next.
    const phymem::UniquePage reused = phymem::alloc();
    KTEST_ASSERT(static_cast<bool>(reused));
    KTEST_EXPECT_EQ(reused.get(), saved[0]);
}

KTEST_CASE(mm, heap_size_classes) {
    void* blocks[heap::CLASS_COUNT]{};

    for(size_t cls = 0; cls < heap::CLASS_COUNT; ++cls) {
        const size_t size = heap::class_size(cls);
        blocks[cls] = heap::alloc(size - 3);
        KTEST_ASSERT_NE(blocks[cls], nullptr);

        const Vaddr addr = vaddr(blocks[cls]);
        KTEST_EXPECT_EQ(to_uint64(addr) % size, uint64_t{0});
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

    // Over-aligned allocation promotes into the matching size-class arena.
    void* aligned = heap::alloc(16, 256);
    KTEST_ASSERT_NE(aligned, nullptr);
    KTEST_EXPECT_EQ(reinterpret_cast<uintptr_t>(aligned) % 256, uintptr_t{0});
    KTEST_EXPECT(range_contains(vm::k::heap_arena(heap::class_of(256)),
                                vm::k::heap_arena(heap::class_of(256) + 1),
                                vaddr(aligned)));
    heap::free(aligned);
    heap::free(nullptr);

    auto* boxed = new uint64_t{0xdead'beef'cafe'babeull};
    KTEST_ASSERT_NE(boxed, nullptr);
    KTEST_EXPECT_EQ(*boxed, 0xdead'beef'cafe'babeull);
    delete boxed;
}

KTEST_CASE(mm, kstack_slots_and_pagetable) {
    vm::k::UniqueStack first = vm::k::alloc_stack();
    vm::k::UniqueStack second = vm::k::alloc_stack();
    KTEST_ASSERT(static_cast<bool>(first));
    KTEST_ASSERT(static_cast<bool>(second));
    KTEST_EXPECT_NE(first.get(), second.get());
    KTEST_EXPECT(range_contains(vm::k::STACK_WINDOW_BASE, vm::k::STACK_TOP, first.get()));
    KTEST_EXPECT(range_contains(vm::k::STACK_WINDOW_BASE, vm::k::STACK_TOP, second.get()));

    // Distinct slots stay separated by at least STACK_SLOT_SIZE (stack + guard).
    const uint64_t distance =
        first.get() > second.get() ? (first.get() - second.get()) : (second.get() - first.get());
    KTEST_EXPECT(distance >= vm::k::STACK_SLOT_SIZE);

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
    // heap 256..262, and shared root-508 kstack) while leaving user entries
    // 128..255 private and zero-initialized.
    vm::UniquePageTable proc_pt = vm::create_process_pagetable();
    KTEST_ASSERT(static_cast<bool>(proc_pt));
    KTEST_EXPECT_NE(proc_pt.get(), vm::k::pagetable());
    const auto* kernel_root = to_pointer<const riscv::PageTable>(vm::k::p2v(vm::k::pagetable()));
    const auto* proc_root = to_pointer<const riscv::PageTable>(vm::k::p2v(proc_pt.get()));
    KTEST_EXPECT_EQ((*proc_root)[2], (*kernel_root)[2]);
    KTEST_EXPECT_EQ((*proc_root)[128], uint64_t{0});
    KTEST_EXPECT_EQ((*proc_root)[255], uint64_t{0});
    KTEST_EXPECT_EQ((*proc_root)[256], (*kernel_root)[256]);
    KTEST_EXPECT_EQ((*proc_root)[508], (*kernel_root)[508]);
    KTEST_EXPECT(((*proc_root)[508] & riscv::PTE_V) != 0);
}

KTEST_CASE(mm, unique_ptr_and_resource) {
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
        auto guard = make_unique_resource<NO_SENTINEL>(uint32_t{7},
                                                       [&](uint32_t) noexcept { ++cleanup_calls; });
        KTEST_EXPECT(static_cast<bool>(guard));
        KTEST_EXPECT_EQ(guard.get(), uint32_t{7});
    }
    KTEST_EXPECT_EQ(cleanup_calls, uint32_t{1});
}

KTEST_CASE(mm, user_memory_copy) {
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
        vm::u::map_page(pt.get(), base_va, std::move(rw_page0), riscv::PTE_R | riscv::PTE_W));
    KTEST_ASSERT(vm::u::map_page(pt.get(),
                                 base_va + riscv::PGSIZE,
                                 std::move(rw_page1),
                                 riscv::PTE_R | riscv::PTE_W));
    KTEST_ASSERT(vm::u::map_page(pt.get(), ro_va, std::move(ro_page), riscv::PTE_R));

    // Cross-page copy_to_user and copy_from_user.
    char src[32]{};
    for(size_t i = 0; i < sizeof(src); ++i) {
        src[i] = static_cast<char>('A' + (i % 26));
    }
    const Vaddr cross_va = base_va + riscv::PGSIZE - 12;
    KTEST_EXPECT(vm::copy_to_user(pt.get(), cross_va, src, sizeof(src)));

    char dst[32]{};
    KTEST_EXPECT(vm::copy_from_user(pt.get(), dst, cross_va, sizeof(dst)));
    KTEST_EXPECT_EQ(memcmp(src, dst, sizeof(src)), 0);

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

KTEST_CASE(mm, kernel_translate) {
    // Direct-map sections enforce W^X permissions.
    static uint64_t s_data_var = 0x1234'5678ull;
    const Vaddr data_va = vaddr(&s_data_var) + 3;
    const auto data_pa = vm::k::translate(data_va, riscv::PTE_R | riscv::PTE_W);
    KTEST_ASSERT(data_pa.has_value());
    KTEST_EXPECT_EQ(*data_pa, vm::k::v2p(data_va));

    if(linker::RODATA.size() != 0) {
        const Vaddr rodata_va = vaddr(linker::RODATA.start);
        KTEST_EXPECT(vm::k::translate(rodata_va, riscv::PTE_R).has_value());
        KTEST_EXPECT(!vm::k::translate(rodata_va, riscv::PTE_R | riscv::PTE_W).has_value());
    }

    const Vaddr text_va = vaddr(linker::TEXT.start);
    KTEST_EXPECT(vm::k::translate(text_va, riscv::PTE_R | riscv::PTE_X).has_value());
    KTEST_EXPECT(!vm::k::translate(text_va, riscv::PTE_R | riscv::PTE_W).has_value());

    // High-half heap allocations preserve byte offset and allow R|W.
    auto* heap_obj = static_cast<uint8_t*>(heap::alloc(128));
    KTEST_ASSERT_NE(heap_obj, nullptr);
    const Vaddr heap_va = vaddr(heap_obj + 17);
    const auto heap_pa = vm::k::translate(heap_va, riscv::PTE_R | riscv::PTE_W);
    KTEST_ASSERT(heap_pa.has_value());
    KTEST_EXPECT_EQ(to_uint64(*heap_pa) & riscv::PGOFFSET_MASK,
                    to_uint64(heap_va) & riscv::PGOFFSET_MASK);
    heap::free(heap_obj);

    // Current thread kernel stack variable translates as R|W; guard page fails.
    volatile uint64_t stack_local = 42;
    const Vaddr stack_va = vaddr(const_cast<const uint64_t*>(&stack_local));
    KTEST_EXPECT(range_contains(vm::k::STACK_WINDOW_BASE, vm::k::STACK_TOP, stack_va));
    KTEST_EXPECT(vm::k::translate(stack_va, riscv::PTE_R | riscv::PTE_W).has_value());

    const uint64_t offset_from_top = vm::k::STACK_TOP - stack_va;
    const uint64_t slot_index = offset_from_top / vm::k::STACK_SLOT_SIZE;
    const Vaddr guard_va = vm::k::stack_slot_base(slot_index) - riscv::PGSIZE;
    KTEST_EXPECT(!vm::k::translate(guard_va, riscv::PTE_R).has_value());

    // User addresses and non-canonical Sv39 addresses are rejected.
    KTEST_EXPECT(!vm::k::translate(vm::u::BASE, riscv::PTE_R).has_value());
    KTEST_EXPECT(!vm::k::translate(vaddr(0x0000'8000'0000'0000ull), riscv::PTE_R).has_value());
}

KTEST_SMP_CASE(mm, smp_allocators) {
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

        KTEST_EXPECT_EQ(page_words[0], tag);
        KTEST_EXPECT_EQ(page_words[511], ~tag);
        KTEST_EXPECT_EQ(obj[0], tag ^ 0x1234'5678ull);
        KTEST_EXPECT_EQ(obj[size / sizeof(uint64_t) - 1], ~(tag ^ 0x1234'5678ull));

        heap::free(obj);
    }
}

}  // namespace
