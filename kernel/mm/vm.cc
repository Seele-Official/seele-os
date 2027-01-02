#include "mm/vm.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <source_location>
#include <span>
#include <string.h>

#include "linker.h"
#include "concurrency/spinlock.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/sv39.h"
#include "util/lock_guard.h"

namespace {

// The shared kernel root page table, built once by vm::k::init(). Loaded
// directly into `satp` for the system process on every hart, and used as the
// parent template when `vm::create_process_pagetable()` clones frozen kernel
// subtrees into a new process root. Root entries reserved here are final once
// init() returns; runtime heap and kernel-stack growth only mutates lower
// page-table levels.
riscv::PageTable* g_kernel_pagetable = nullptr;

// Leaf/table statistics collected during `vm::k::init()`.
vm::map_stats g_direct_map_stats{};

// Serializes runtime mutation of shared kernel page-table subtrees (heap arenas
// and the shared kernel-stack window). Every process root shares the same
// level-1 tables under those reserved root entries, so intermediate table
// allocation and leaf insertion must not race between harts.
Spinlock g_kernel_pt_lock{};

constexpr uint64_t PTE_KERNEL_RW = riscv::PTE_R | riscv::PTE_W;
constexpr uint64_t SFENCE_LEAF_THRESHOLD = 16;

// The shared kernel-stack window occupies Sv39 root entry 508 (one 1 GiB
// level-2 entry backed by a single shared level-1 table). Every slot consists
// of `STACK_SIZE` mapped bytes above an unmapped `STACK_GUARD_SIZE` guard page,
// all contained within root entry 508.
constexpr uint64_t KSTACK_ROOT_INDEX = vm::detail::vpn<2>(vm::k::STACK_WINDOW_BASE);
static_assert(KSTACK_ROOT_INDEX == 508, "the kstack window must be root entry 508");
static_assert(to_uint64(vm::k::STACK_WINDOW_BASE) % riscv::sv39::PGSIZE_1G == 0,
              "the kstack window must start on an Sv39 level-2 boundary");
static_assert(vm::k::STACK_WINDOW_SIZE == riscv::sv39::PGSIZE_1G,
              "the kstack window must span one 1 GiB Sv39 root entry");
static_assert(vm::detail::vpn<2>(vm::k::STACK_TOP - 1) == KSTACK_ROOT_INDEX,
              "the kstack window must stay inside root entry 508");
static_assert(vm::k::STACK_SIZE % riscv::PGSIZE == 0, "a kernel stack must be page sized");
static_assert(vm::k::STACK_GUARD_SIZE >= riscv::PGSIZE,
              "every stack needs at least one unmapped guard page below it");
static_assert(vm::k::STACK_GUARD_SIZE % riscv::PGSIZE == 0, "a stack gap must be page sized");
static_assert(vm::k::STACK_SLOT_SIZE % riscv::PGSIZE == 0, "a stack slot must be page sized");
static_assert(vm::k::STACK_MAX_THREADS >= 2,
              "the kstack window must hold at least the idle and userland threads");
static_assert(vm::k::STACK_MAX_THREADS * vm::k::STACK_SLOT_SIZE <= vm::k::STACK_WINDOW_SIZE,
              "thread stacks must not exceed the planned kstack window");
static_assert(vm::detail::vpn<2>(vm::k::STACK_BASE) == KSTACK_ROOT_INDEX,
              "slot 0's stack must start in the kstack window's root entry");
static_assert(vm::detail::vpn<2>(vm::k::stack_slot_base(vm::k::STACK_MAX_THREADS - 1)) ==
                  KSTACK_ROOT_INDEX,
              "the lowest stack must stay in the kstack window's root entry");
static_assert(to_uint64(vm::k::stack_slot_base(vm::k::STACK_MAX_THREADS - 1)) -
                      vm::k::STACK_GUARD_SIZE >=
                  to_uint64(vm::k::STACK_WINDOW_BASE),
              "the lowest stack's guard page must stay inside the kstack window");

// Sv39 root-table partition:
//   - 0..127:   direct map (128 GiB, frozen and copied; may hold 1 GiB leaves)
//   - 128..255: private per-process user space (128 GiB, zero in kernel root)
//   - 256:      shared kernel heap arenas (12 x 64 MiB = 768 MiB, frozen table link)
//   - 508:      shared kernel-stack window (1 GiB, frozen table link)
constexpr uint64_t DIRECT_MAP_ROOT_COUNT = vm::detail::vpn<2>(vm::k::p2v(vm::k::DIRECT_MAP_END));
constexpr uint64_t USER_ROOT_BEGIN = vm::detail::vpn<2>(vm::u::BASE);
constexpr uint64_t USER_ROOT_END = vm::detail::vpn<2>(vm::u::TOP - 1) + 1;
constexpr uint64_t HEAP_ROOT_BEGIN = vm::detail::vpn<2>(vm::k::heap_arena(0));
constexpr uint64_t HEAP_ROOT_END =
    vm::detail::vpn<2>(vm::k::heap_arena(vm::k::HEAP_ARENA_COUNT) - 1) + 1;

static_assert(DIRECT_MAP_ROOT_COUNT == 128, "direct map must occupy root entries 0..127");
static_assert(USER_ROOT_BEGIN == DIRECT_MAP_ROOT_COUNT,
              "user space must start immediately above the direct map");
static_assert(USER_ROOT_END == 256, "user space must end at the top of Sv39's low half");
static_assert(HEAP_ROOT_BEGIN == 256, "heap window must start at root entry 256");
static_assert(HEAP_ROOT_END == 257, "heap arenas fit inside Sv39 root entry 256");
static_assert(HEAP_ROOT_END <= KSTACK_ROOT_INDEX,
              "heap root entries must stay below the kstack root entry");

static_assert(to_uint64(vm::k::HEAP_BASE) == 0xffff'ffc0'0000'0000ull,
              "the heap window must start at the bottom of Sv39's high half");
static_assert(to_uint64(vm::k::HEAP_BASE) % riscv::sv39::PGSIZE_1G == 0,
              "heap window must start on an Sv39 level-2 boundary");
static_assert(to_uint64(vm::k::HEAP_BASE) % vm::k::HEAP_ARENA_SIZE == 0,
              "heap arena 0 must be aligned to HEAP_ARENA_SIZE");
static_assert(vm::k::HEAP_ARENA_SIZE % riscv::sv39::PGSIZE_2M == 0,
              "a heap arena must align to Sv39 level-1 entries");
static_assert(vm::k::HEAP_ARENA_COUNT * vm::k::HEAP_ARENA_SIZE <= riscv::sv39::PGSIZE_1G,
              "all heap arenas fit within one 1 GiB Sv39 root entry");
static_assert(vm::k::heap_arena(vm::k::HEAP_ARENA_COUNT) <= vm::k::STACK_WINDOW_BASE,
              "the heap window must stay below the kstack window");
static_assert(vm::u::BASE == vm::k::p2v(vm::k::DIRECT_MAP_END),
              "user space must begin at DIRECT_MAP_END");
static_assert(to_uint64(vm::u::STACK_TOP) % 16 == 0,
              "initial user stack pointer must preserve 16-byte psABI alignment");
static_assert(vm::u::LOAD_LIMIT > vm::u::BASE && vm::u::STACK_BASE < vm::u::STACK_TOP,
              "user load region and user stack must be non-empty");

// Convert a page-table physical address to its writable direct-map pointer.
[[nodiscard]] riscv::PageTable* PA2PT(Paddr pa) noexcept {
    SEELE_DASSERT(range_contains(vm::k::DIRECT_MAP_BASE, vm::k::DIRECT_MAP_END, pa),
                  "PA2PT: page table {:#x} is outside the direct map",
                  pa);
    return to_pointer<riscv::PageTable>(vm::k::p2v(pa));
}

struct KernelTableOps {
    [[nodiscard]] static riscv::PageTable* pa_to_table(Paddr pa) noexcept {
        return PA2PT(pa);
    }

    [[nodiscard]] static Paddr table_to_pa(const riscv::PageTable* table) noexcept {
        return vm::k::v2p(vaddr(table));
    }

    [[nodiscard]] static riscv::PageTable* alloc_table() noexcept {
        phymem::UniquePage page = phymem::alloc();
        if(!page) {
            return nullptr;
        }
        riscv::PageTable* const table = PA2PT(page.release().addr);
        memset(table, 0, sizeof(riscv::PageTable));
        return table;
    }
};

static_assert(vm::detail::page_table_reader<KernelTableOps> &&
              vm::detail::page_table_ops<KernelTableOps>);

void flush_local_tlb(Vaddr va, uint64_t size, uint64_t leaf_step) noexcept {
    if(size == 0) {
        return;
    }
    if(size / leaf_step <= SFENCE_LEAF_THRESHOLD) {
        for(uint64_t offset = 0; offset < size; offset += leaf_step) {
            riscv::sfence_vma(to_uint64(va + offset));
        }
        return;
    }
    riscv::sfence_vma();
}

[[nodiscard]] std::optional<vm::Translation>
    to_public_translation(std::optional<vm::detail::Translation> tr) noexcept {
    if(!tr.has_value()) {
        return std::nullopt;
    }
    return vm::Translation{
        .pa = tr->pa,
        .page_size = tr->page_size,
        .perm = tr->perm,
    };
}

void copy_frozen_root_table(riscv::PageTable* dst, uint64_t index) noexcept {
    const riscv::PageTableEntry pte = (*g_kernel_pagetable)[index];
    if(vm::detail::is_valid(pte)) {
        SEELE_ASSERT(vm::detail::is_table(pte),
                     "vm: kernel root entry {} is not a table link",
                     index);
    }
    (*dst)[index] = pte;
}

}  // namespace

namespace vm {

void enable(Paddr pagetable) noexcept {
    SEELE_ASSERT(g_kernel_pagetable != nullptr, "vm: enable() before init()");
    SEELE_ASSERT(!is_null(pagetable) && is_page_aligned(pagetable) &&
                     range_contains(k::DIRECT_MAP_BASE, k::DIRECT_MAP_END, pagetable),
                 "vm: enable: {:#x} is not a page inside the direct map",
                 pagetable);

    riscv::csrw(riscv::registers::satp, make_satp(pagetable));
    // Publish writes to the root and reserved level-1 tables and drop any stale
    // translations cached while satp was 0.
    riscv::sfence_vma();
}

void switch_satp(uint64_t satp_value) noexcept {
    SEELE_ASSERT(satp_value != 0, "vm: switch_satp() with zero satp");
    riscv::sfence_vma();
    riscv::csrw(riscv::registers::satp, satp_value);
    riscv::sfence_vma();
}

void ProcessPageTableDeleter::operator() (Paddr root_pa) const noexcept {
    SEELE_ASSERT(riscv::csrr(riscv::registers::satp) != make_satp(root_pa),
                 "vm: destroying process page table while still active on this hart");
    u::destroy_mappings(root_pa);
    phymem::free(phymem::PageBlock{root_pa, riscv::PGSIZE});
}

UniquePageTable create_process_pagetable() noexcept {
    SEELE_ASSERT(g_kernel_pagetable != nullptr, "vm: create_process_pagetable() before init()");

    phymem::UniquePage root_pa = phymem::alloc();
    if(!root_pa) {
        SEELE_PANIC("vm: out of memory allocating a process page table");
    }
    riscv::PageTable* const root = PA2PT(root_pa.get());
    memset(root, 0, sizeof(riscv::PageTable));

    // Direct map entries 0..127 may be 1 GiB leaf PTEs or table links.
    for(uint64_t index = 0; index < DIRECT_MAP_ROOT_COUNT; ++index) {
        (*root)[index] = (*g_kernel_pagetable)[index];
    }
    for(uint64_t index = HEAP_ROOT_BEGIN; index < HEAP_ROOT_END; ++index) {
        copy_frozen_root_table(root, index);
    }
    copy_frozen_root_table(root, KSTACK_ROOT_INDEX);

    return UniquePageTable{root_pa.release().addr};
}

bool copy_from_user(Paddr root_pa, void* dst, Vaddr src_va, size_t size) noexcept {
    if(size == 0) {
        return true;
    }
    if(dst == nullptr || !u::contains(src_va, size)) {
        return false;
    }

    auto* const out = static_cast<std::byte*>(dst);
    size_t done = 0;
    while(done < size) {
        const Vaddr cur = src_va + done;
        const std::optional<Translation> tr = u::translate(root_pa, cur, riscv::PTE_R);
        if(!tr.has_value()) {
            return false;
        }
        const size_t chunk = std::min(size - done, static_cast<size_t>(tr->remaining()));
        memcpy(out + done, to_pointer<const void>(k::p2v(tr->pa)), chunk);
        done += chunk;
    }
    return true;
}

bool copy_to_user(Paddr root_pa, Vaddr dst_va, const void* src, size_t size) noexcept {
    if(size == 0) {
        return true;
    }
    if(src == nullptr || !u::contains(dst_va, size)) {
        return false;
    }

    const auto* const in = static_cast<const std::byte*>(src);
    size_t done = 0;
    while(done < size) {
        const Vaddr cur = dst_va + done;
        const std::optional<Translation> tr =
            u::translate(root_pa, cur, riscv::PTE_R | riscv::PTE_W);
        if(!tr.has_value()) {
            return false;
        }
        const size_t chunk = std::min(size - done, static_cast<size_t>(tr->remaining()));
        memcpy(to_pointer<void>(k::p2v(tr->pa)), in + done, chunk);
        done += chunk;
    }
    return true;
}

namespace k {
namespace {

// Intrusive free list + high-water mark for guarded kernel-stack slots.
// Freed slots thread their link into the lowest mapped bytes of the stack
// itself, keeping pages mapped so reuse is O(1) and requires no cross-hart TLB
// shootdown.
struct stack_free_node {
    stack_free_node* next;
};

Spinlock g_stack_lock{};
stack_free_node* g_stack_free_list = nullptr;
uint64_t g_stack_next_slot = 0;
size_t g_live_kstacks = 0;

// Physical 4 KiB pages permanently consumed after `vm::k::init()` by runtime
// `vm::k::map()` and fresh `alloc_stack()` mappings (including intermediate
// kernel page tables). Guarded by `g_kernel_pt_lock`.
size_t g_permanent_pages = 0;

// Link a fresh, zeroed level-1 table into root entry `index`, with V only so
// walk sees a table pointer rather than a leaf. Called during init() before
// paging is enabled; the entry is frozen afterwards so process root tables can
// copy it without going stale.
void reserve_empty_level1(riscv::PageTable* root, uint64_t index, const char* name) noexcept {
    phymem::UniquePage page = phymem::alloc();
    if(!page) {
        SEELE_PANIC("vm: out of memory reserving the {} root entry {}", name, index);
    }

    riscv::PageTable* const table = PA2PT(page.release().addr);
    memset(table, 0, sizeof(riscv::PageTable));
    (*root)[index] = detail::pa_to_pte(v2p(vaddr(table))) | riscv::PTE_V;
}

// Assert every kernel root entry covering [va, va + size) was reserved by
// init(): valid and V-only (table link, not a leaf).
void require_reserved_root(
    Vaddr va,
    uint64_t size,
    std::source_location location = std::source_location::current()) noexcept {
    SEELE_ASSERT_AT(location,
                    size != 0 && is_page_aligned(va) && is_page_multiple(size) &&
                        range_fits(va, size),
                    "vm: root range check: va={:#x} size={:#x} is not a page-aligned range",
                    va,
                    size);
    const Vaddr end = va + size;
    for(uint64_t index = detail::vpn<2>(va); index <= detail::vpn<2>(end - 1); ++index) {
        const riscv::PageTableEntry pte = (*g_kernel_pagetable)[index];
        SEELE_ASSERT_AT(location,
                        detail::is_table(pte),
                        "vm: root entry {} for [{:#x}, {:#x}) is not a reserved table",
                        index,
                        va,
                        end);
    }
}

[[nodiscard]] uint64_t leaf_perm(riscv::PageTable* table, Vaddr va) noexcept {
    const auto tr = detail::translate<KernelTableOps>(table, va, 0, false);
    return tr.has_value() ? tr->perm : 0;
}

// Round [base, base + size) out to whole pages and clamp to the direct map.
[[nodiscard]] std::optional<phys_range> direct_range(Paddr base, uint64_t size) noexcept {
    if(size == 0 || base >= DIRECT_MAP_END) {
        return std::nullopt;
    }
    if(size > DIRECT_MAP_END - base) {
        size = DIRECT_MAP_END - base;
    }
    const Paddr begin = align_down(base);
    const Paddr end = align_up(range_end(base, size));
    return phys_range{begin, end - begin};
}

void map_direct_section(std::byte* begin,
                        std::byte* end,
                        uint64_t perm,
                        detail::map_stats& stats) noexcept {
    if(begin == end) {
        return;
    }
    const Vaddr va = vaddr(begin);
    const uint64_t size = static_cast<uint64_t>(end - begin);
    if(!detail::map_range<KernelTableOps>(g_kernel_pagetable,
                                          va,
                                          v2p(va),
                                          size,
                                          perm,
                                          detail::PageLevel::L2,
                                          &stats)) {
        SEELE_PANIC("vm: out of memory mapping the kernel image");
    }
}

[[nodiscard]] std::size_t largest_buddy_chunk(uint64_t remaining) noexcept {
    std::size_t chunk = phymem::MIN_SIZE;
    while(chunk < phymem::MAX_SIZE && (chunk << 1) <= remaining) {
        chunk <<= 1;
    }
    return chunk;
}

}  // namespace

void init(const platform::MemoryMap& memory, std::span<const platform::Device> devices) {
    SEELE_DASSERT(g_kernel_pagetable == nullptr, "vm::k::init() called more than once");
    phymem::UniquePage root = phymem::alloc();
    if(!root) {
        SEELE_PANIC("vm: out of memory allocating the kernel page table");
    }
    g_kernel_pagetable = PA2PT(root.release().addr);
    memset(g_kernel_pagetable, 0, sizeof(riscv::PageTable));
    detail::map_stats stats{};
    g_direct_map_stats = {};
    g_stack_free_list = nullptr;
    g_stack_next_slot = 0;
    g_live_kstacks = 0;
    g_permanent_pages = 0;

    // Keep physical page 0 unmapped so kernel null dereferences fault even if
    // firmware places RAM or MMIO at address 0 while PAGE_OFFSET == 0.
    const Paddr image_start = v2p(vaddr(linker::IMAGE.start));
    const Paddr image_end = v2p(vaddr(linker::IMAGE.end));
    const Paddr stack_start = v2p(vaddr(linker::BOOT_STACK.start));
    const Paddr stack_end = v2p(vaddr(linker::BOOT_STACK.end));
    SEELE_ASSERT(image_start >= paddr(riscv::PGSIZE),
                 "vm: kernel image ({:#x}) overlaps physical page 0",
                 image_start);
    SEELE_ASSERT(stack_start >= paddr(riscv::PGSIZE),
                 "vm: boot stacks ({:#x}) overlap physical page 0",
                 stack_start);

    // Map kernel image permission groups (W^X) and boot stacks directly first:
    //   .text                          R+X
    //   .rodata                        R
    //   .data + .init_array + .bss     R+W
    //   .stack                         R+W
    map_direct_section(linker::TEXT.start,
                       linker::RODATA.start,
                       riscv::PTE_R | riscv::PTE_X,
                       stats);
    map_direct_section(linker::RODATA.start, linker::DATA.start, riscv::PTE_R, stats);
    map_direct_section(linker::DATA.start, linker::IMAGE.end, PTE_KERNEL_RW, stats);
    map_direct_section(linker::BOOT_STACK.start, linker::BOOT_STACK.end, PTE_KERNEL_RW, stats);

    // Collect all RAM, reserved, and device MMIO ranges into normalized sets,
    // then subtract the already-mapped kernel image and boot stacks, physical
    // page 0, and any `/reserved-memory` `no-map` regions so the remainder can
    // be greedily covered with 1 GiB / 2 MiB / 4 KiB leaves. `direct_excl`
    // (including `no-map` and page 0) takes precedence over `raw_ranges`
    // (including MMIO windows), so any conflicting page stays unmapped.
    constexpr size_t MAX_RAW_RANGES = 2 * platform::MAX_REGIONS + platform::MAX_RESOURCES;
    PhysRangeSet<MAX_RAW_RANGES> raw_ranges{};

    auto append_ranges = [&](std::span<const phys_range> list) noexcept {
        for(const phys_range& region: list) {
            if(const auto clamped = direct_range(region.base, region.size)) {
                SEELE_ASSERT(raw_ranges.insert(*clamped),
                             "vm: direct-map range count exceeds capacity ({})",
                             MAX_RAW_RANGES);
            }
        }
    };

    append_ranges(memory.usable());
    append_ranges(memory.reserved());
    for(const platform::Device& entry: devices) {
        append_ranges(entry.mmios());
    }

    constexpr size_t MAX_DIRECT_EXCL = 3 + platform::MAX_REGIONS;
    PhysRangeSet<MAX_DIRECT_EXCL> direct_excl{};
    if(linker::IMAGE.size() != 0) {
        SEELE_ASSERT(direct_excl.insert(image_start, linker::IMAGE.size()));
    }
    if(linker::BOOT_STACK.size() != 0) {
        SEELE_ASSERT(direct_excl.insert(stack_start, linker::BOOT_STACK.size()));
    }
    SEELE_ASSERT(direct_excl.insert(paddr(0), riscv::PGSIZE));
    // Spot-check the first and last page of each clamped `no-map` range.
    for(const phys_range& region: memory.no_map()) {
        if(const auto clamped = direct_range(region.base, region.size)) {
            const Paddr nm_end = range_end(clamped->base, clamped->size);
            SEELE_ASSERT(!ranges_overlap(clamped->base, nm_end, image_start, image_end),
                         "vm: no-map region {}+{:#018x} overlaps kernel image",
                         region.base,
                         region.size);
            SEELE_ASSERT(!ranges_overlap(clamped->base, nm_end, stack_start, stack_end),
                         "vm: no-map region {}+{:#018x} overlaps boot stacks",
                         region.base,
                         region.size);
            SEELE_ASSERT(direct_excl.insert(*clamped),
                         "vm: direct-map exclusion count exceeds capacity ({})",
                         MAX_DIRECT_EXCL);
        }
    }

    raw_ranges.for_each_difference(direct_excl, [&](const phys_range& range) noexcept {
        if(!detail::map_range<KernelTableOps>(g_kernel_pagetable,
                                              p2v(range.base),
                                              range.base,
                                              range.size,
                                              PTE_KERNEL_RW,
                                              detail::PageLevel::L2,
                                              &stats)) {
            SEELE_PANIC("vm: out of memory building the kernel page tables");
        }
    });

    g_direct_map_stats = map_stats{
        .leaf_1g = stats.leaf_1g,
        .leaf_2m = stats.leaf_2m,
        .leaf_4k = stats.leaf_4k,
        .tables_allocated = stats.tables_allocated,
    };

    // Reserve empty level-1 tables for the shared heap root entry (256, holding
    // all 12 64 MiB arenas) and for the shared kernel-stack window (508) so
    // every shared root entry is final when init() returns. Root entries
    // 128..255 stay empty for per-process user mappings.
    for(uint64_t index = USER_ROOT_BEGIN; index < USER_ROOT_END; ++index) {
        SEELE_ASSERT(!detail::is_valid((*g_kernel_pagetable)[index]),
                     "vm: user root entry {} is unexpectedly occupied by the direct map",
                     index);
    }
    for(uint64_t index = HEAP_ROOT_BEGIN; index < HEAP_ROOT_END; ++index) {
        SEELE_ASSERT(!detail::is_valid((*g_kernel_pagetable)[index]),
                     "vm: the direct map already uses heap root entry {}",
                     index);
    }
    SEELE_ASSERT(!detail::is_valid((*g_kernel_pagetable)[KSTACK_ROOT_INDEX]),
                 "vm: root entry {} is already in use",
                 KSTACK_ROOT_INDEX);

    for(uint64_t index = HEAP_ROOT_BEGIN; index < HEAP_ROOT_END; ++index) {
        reserve_empty_level1(g_kernel_pagetable, index, "heap");
    }
    reserve_empty_level1(g_kernel_pagetable, KSTACK_ROOT_INDEX, "kstack");

    SEELE_ASSERT((leaf_perm(g_kernel_pagetable, vaddr(linker::TEXT.start)) &
                  riscv::sv39::PTE_RWX) == (riscv::PTE_R | riscv::PTE_X),
                 "vm: .text is not read/execute");
    if(linker::RODATA.size() != 0) {
        SEELE_ASSERT((leaf_perm(g_kernel_pagetable, vaddr(linker::RODATA.start)) &
                      riscv::sv39::PTE_RWX) == riscv::PTE_R,
                     "vm: .rodata is not read-only");
    }
    SEELE_ASSERT((leaf_perm(g_kernel_pagetable, vaddr(linker::DATA.start)) &
                  riscv::sv39::PTE_RWX) == (riscv::PTE_R | riscv::PTE_W),
                 "vm: .data is not read/write");
    SEELE_ASSERT(
        !detail::translate<KernelTableOps>(g_kernel_pagetable, vaddr(uint64_t{0}), 0, false)
             .has_value(),
        "vm: null page (VA 0) must remain unmapped");
    // Spot-check the first and last page of each clamped `no-map` range.
    for(const phys_range& region: memory.no_map()) {
        if(const auto clamped = direct_range(region.base, region.size)) {
            const Vaddr first_va = p2v(clamped->base);
            const Vaddr last_va = p2v(clamped->base + (clamped->size - riscv::PGSIZE));
            SEELE_ASSERT(!detail::translate<KernelTableOps>(g_kernel_pagetable, first_va, 0, false)
                              .has_value(),
                         "vm: no-map region start {} must remain unmapped",
                         first_va);
            SEELE_ASSERT(!detail::translate<KernelTableOps>(g_kernel_pagetable, last_va, 0, false)
                              .has_value(),
                         "vm: no-map region end {} must remain unmapped",
                         last_va);
        }
    }

    LOG_INFO("vm: kernel page table at {}, direct map 1G={} 2M={} 4K={} (tables={})",
             v2p(vaddr(g_kernel_pagetable)),
             g_direct_map_stats.leaf_1g,
             g_direct_map_stats.leaf_2m,
             g_direct_map_stats.leaf_4k,
             g_direct_map_stats.tables_allocated);
    LOG_INFO("vm: shared kstack window [{}, {}), {} slots of {} bytes; heap window [{}, {})",
             STACK_WINDOW_BASE,
             STACK_TOP,
             STACK_MAX_THREADS,
             STACK_SIZE,
             HEAP_BASE,
             heap_arena(HEAP_ARENA_COUNT));
}

Paddr pagetable() noexcept {
    SEELE_ASSERT(g_kernel_pagetable != nullptr, "vm::k::pagetable() before init()");
    return v2p(vaddr(g_kernel_pagetable));
}

const map_stats& direct_map_stats() noexcept {
    SEELE_ASSERT(g_kernel_pagetable != nullptr, "vm::k::direct_map_stats() before init()");
    return g_direct_map_stats;
}

runtime_stats stats() noexcept {
    runtime_stats out{};
    {
        LockGuard stack_guard{g_stack_lock};
        out.live_kstacks = g_live_kstacks;
    }
    {
        LockGuard pt_guard{g_kernel_pt_lock};
        out.permanent_pages = g_permanent_pages;
    }
    return out;
}

UniqueStack alloc_stack() noexcept {
    SEELE_ASSERT(g_kernel_pagetable != nullptr, "vm::k::alloc_stack() before init()");

    LockGuard guard{g_stack_lock};
    if(g_stack_free_list != nullptr) {
        stack_free_node* const node = g_stack_free_list;
        g_stack_free_list = node->next;
        ++g_live_kstacks;
        return UniqueStack{vaddr(node)};
    }

    if(g_stack_next_slot >= STACK_MAX_THREADS) {
        return {};
    }

    // Greedily gather buddy blocks covering STACK_SIZE (single allocation when
    // STACK_SIZE is a power-of-two <= MAX_SIZE and unfragmented, otherwise
    // degrading down to MIN_SIZE). On physical OOM, RAII returns every block
    // without touching page tables or consuming a slot.
    constexpr size_t MAX_STACK_BLOCKS = STACK_SIZE / riscv::PGSIZE;
    phymem::UniquePage blocks[MAX_STACK_BLOCKS]{};
    size_t block_count = 0;
    uint64_t remaining = STACK_SIZE;

    while(remaining > 0) {
        std::size_t chunk = largest_buddy_chunk(remaining);
        phymem::UniquePage blk{};
        while(chunk >= phymem::MIN_SIZE) {
            blk = phymem::alloc(chunk);
            if(blk) {
                break;
            }
            chunk >>= 1;
        }
        if(!blk) {
            return {};
        }
        SEELE_ASSERT(block_count < MAX_STACK_BLOCKS, "vm::k::alloc_stack: block list overflow");
        remaining -= blk.size();
        blocks[block_count++] = std::move(blk);
    }

    const Vaddr base = stack_slot_base(g_stack_next_slot);
    {
        LockGuard pt_guard{g_kernel_pt_lock};
        detail::map_stats ms{};
        uint64_t offset = 0;
        for(size_t i = 0; i < block_count; ++i) {
            const uint64_t blk_size = blocks[i].size();
            const detail::PageLevel max_level =
                blk_size >= riscv::sv39::PGSIZE_2M ? detail::PageLevel::L1 : detail::PageLevel::L0;
            if(!detail::map_range<KernelTableOps>(g_kernel_pagetable,
                                                  base + offset,
                                                  blocks[i].get(),
                                                  blk_size,
                                                  PTE_KERNEL_RW,
                                                  max_level,
                                                  &ms)) {
                SEELE_PANIC("vm::k::alloc_stack: out of memory mapping kernel stack page tables");
            }
            (void)blocks[i].release();
            offset += blk_size;
            g_permanent_pages += static_cast<size_t>(blk_size / riscv::PGSIZE);
        }
        g_permanent_pages += ms.tables_allocated;
        flush_local_tlb(base, STACK_SIZE, riscv::PGSIZE);
    }

    ++g_stack_next_slot;
    ++g_live_kstacks;
    return UniqueStack{base};
}

void StackDeleter::operator() (Vaddr base) const noexcept {
    SEELE_ASSERT(g_kernel_pagetable != nullptr, "vm::k::free_stack() before init()");
    SEELE_ASSERT(range_contains(STACK_WINDOW_BASE, STACK_TOP, base),
                 "vm::k::free_stack({}) is outside the kstack window",
                 base);

    const uint64_t distance_from_top = STACK_TOP - base;
    SEELE_ASSERT(distance_from_top >= STACK_SIZE &&
                     (distance_from_top - STACK_SIZE) % STACK_SLOT_SIZE == 0,
                 "vm::k::free_stack({}) is not a slot base",
                 base);
    const uint64_t slot = (distance_from_top - STACK_SIZE) / STACK_SLOT_SIZE;

    LockGuard guard{g_stack_lock};
    SEELE_ASSERT(slot < g_stack_next_slot,
                 "vm::k::free_stack({}) names unmapped slot {}",
                 base,
                 slot);

    auto* const node = to_pointer<stack_free_node>(base);
    node->next = g_stack_free_list;
    g_stack_free_list = node;
    SEELE_ASSERT(g_live_kstacks > 0, "vm::k::free_stack({}): live kstack underflow", base);
    --g_live_kstacks;
}

void map(Vaddr va, phymem::UniquePage block) noexcept {
    SEELE_ASSERT(g_kernel_pagetable != nullptr, "vm::k::map() before init()");
    SEELE_ASSERT(static_cast<bool>(block), "vm::k::map() with empty block");

    const Paddr pa = block.get();
    const uint64_t size = block.size();
    require_reserved_root(va, size);
    SEELE_ASSERT(range_fits(pa, size) && range_end(pa, size) <= DIRECT_MAP_END,
                 "vm::k::map: [{:#x}, +{:#x}) is outside the direct map",
                 pa,
                 size);

    const detail::PageLevel max_level =
        size >= riscv::sv39::PGSIZE_2M ? detail::PageLevel::L1 : detail::PageLevel::L0;
    const uint64_t leaf_step =
        (max_level == detail::PageLevel::L1 &&
         ((to_uint64(va) | to_uint64(pa)) & (riscv::sv39::PGSIZE_2M - 1)) == 0)
            ? riscv::sv39::PGSIZE_2M
            : riscv::PGSIZE;

    LockGuard guard{g_kernel_pt_lock};
    detail::map_stats ms{};
    if(!detail::map_range<KernelTableOps>(g_kernel_pagetable,
                                          va,
                                          pa,
                                          size,
                                          PTE_KERNEL_RW,
                                          max_level,
                                          &ms)) {
        SEELE_PANIC("vm::k::map: out of memory mapping kernel page tables");
    }
    (void)block.release();
    g_permanent_pages += static_cast<size_t>(size / riscv::PGSIZE) + ms.tables_allocated;
    flush_local_tlb(va, size, leaf_step);
}

std::optional<Translation> translate(Vaddr va, uint64_t required_perm) noexcept {
    SEELE_ASSERT(g_kernel_pagetable != nullptr, "vm::k::translate() before init()");
    if(!detail::is_canonical(va) || vm::u::contains(va, 1)) {
        return std::nullopt;
    }

    // Direct-map root entries 0..127 are frozen after init(), so translating
    // them needs no page-table lock.
    if(detail::vpn<2>(va) < DIRECT_MAP_ROOT_COUNT) {
        return to_public_translation(
            detail::translate<KernelTableOps>(g_kernel_pagetable, va, required_perm, false));
    }

    LockGuard guard{g_kernel_pt_lock};
    return to_public_translation(
        detail::translate<KernelTableOps>(g_kernel_pagetable, va, required_perm, false));
}

}  // namespace k

namespace u {
namespace {

void
    require_process_root(Paddr root_pa,
                         std::source_location location = std::source_location::current()) noexcept {
    SEELE_ASSERT_AT(location,
                    !is_null(root_pa) && is_page_aligned(root_pa) &&
                        range_contains(k::DIRECT_MAP_BASE, k::DIRECT_MAP_END, root_pa),
                    "vm::u: invalid root pagetable {:#x}",
                    root_pa);
    SEELE_ASSERT_AT(location,
                    root_pa != k::pagetable(),
                    "vm::u: must not mutate the shared kernel pagetable");
}

}  // namespace

bool map(Paddr root_pa, Vaddr va, phymem::UniquePage page, uint64_t perm) noexcept {
    require_process_root(root_pa);
    SEELE_ASSERT(static_cast<bool>(page), "vm::u::map() with empty page");
    SEELE_ASSERT(page.size() == riscv::PGSIZE,
                 "vm::u::map: expected 4 KiB page, got {} bytes",
                 page.size());
    SEELE_ASSERT(contains(va, riscv::PGSIZE),
                 "vm::u::map: [{}, +{:#x}) is outside user space",
                 va,
                 riscv::PGSIZE);
    SEELE_ASSERT(range_contains(k::DIRECT_MAP_BASE, k::DIRECT_MAP_END, page.get()),
                 "vm::u::map: {:#x} is outside the direct map",
                 page.get());
    if(!detail::map_range<KernelTableOps>(PA2PT(root_pa),
                                          va,
                                          page.get(),
                                          riscv::PGSIZE,
                                          perm | riscv::PTE_U,
                                          detail::PageLevel::L0)) {
        return false;
    }
    (void)page.release();
    return true;
}

std::optional<Translation> translate(Paddr root_pa, Vaddr va, uint64_t required_perm) noexcept {
    if(!range_contains(BASE, TOP, va)) {
        return std::nullopt;
    }
    return to_public_translation(
        detail::translate<KernelTableOps>(PA2PT(root_pa), va, required_perm, true));
}

bool is_mapped(Paddr root_pa, Vaddr va, size_t size, uint64_t required_perm) noexcept {
    if(!contains(va, size)) {
        return false;
    }
    size_t done = 0;
    while(done < size) {
        const Vaddr cur = va + done;
        const std::optional<Translation> tr = translate(root_pa, cur, required_perm);
        if(!tr.has_value()) {
            return false;
        }
        done += std::min(size - done, static_cast<size_t>(tr->remaining()));
    }
    return true;
}

void destroy_mappings(Paddr root_pa) noexcept {
    require_process_root(root_pa);

    riscv::PageTable* const root = PA2PT(root_pa);
    constexpr size_t ENTRIES_PER_TABLE = riscv::sv39::ENTRIES_PER_TABLE;

    for(uint64_t l2 = USER_ROOT_BEGIN; l2 < USER_ROOT_END; ++l2) {
        const riscv::PageTableEntry l2_pte = (*root)[l2];
        if(!detail::is_valid(l2_pte)) {
            continue;
        }
        SEELE_ASSERT(detail::is_table(l2_pte), "vm::u::destroy_mappings: superpage at l2 {}", l2);
        const Paddr l1_pa = detail::pte_to_pa(l2_pte);
        riscv::PageTable* const l1_table = PA2PT(l1_pa);

        for(size_t l1 = 0; l1 < ENTRIES_PER_TABLE; ++l1) {
            const riscv::PageTableEntry l1_pte = (*l1_table)[l1];
            if(!detail::is_valid(l1_pte)) {
                continue;
            }
            SEELE_ASSERT(detail::is_table(l1_pte),
                         "vm::u::destroy_mappings: superpage at l1 {}",
                         l1);
            const Paddr l0_pa = detail::pte_to_pa(l1_pte);
            riscv::PageTable* const l0_table = PA2PT(l0_pa);

            for(size_t l0 = 0; l0 < ENTRIES_PER_TABLE; ++l0) {
                const riscv::PageTableEntry leaf = (*l0_table)[l0];
                if(!detail::is_valid(leaf)) {
                    continue;
                }
                phymem::free(phymem::PageBlock{detail::pte_to_pa(leaf), riscv::PGSIZE});
            }
            phymem::free(phymem::PageBlock{l0_pa, riscv::PGSIZE});
        }
        phymem::free(phymem::PageBlock{l1_pa, riscv::PGSIZE});
        (*root)[l2] = 0;
    }
}

}  // namespace u

}  // namespace vm
