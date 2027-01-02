#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "arch/riscv.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "platform/device.h"
#include "platform/platform.h"
#include "util/unique_resource.h"

// Sv39 virtual memory layout, page-table operations, and cross-space copies.
//
//   - Direct map (root entries 0..127): identity-mapped image, RAM, and MMIO
//     using greedy 1 GiB / 2 MiB / 4 KiB leaves (see namespace `vm::k`).
//   - Per-process user space (root entries 128..255): private U-mode 4 KiB
//     mappings (see namespace `vm::u`).
//   - Heap window (root entry 256): 12 64 MiB arenas (768 MiB total) sharing
//     one 1 GiB level-2 entry, grown on demand (see namespace `vm::k`).
//   - Shared kernel-stack window (root entry 508): 1 GiB arena of guarded
//     per-thread kernel stacks shared across all harts and processes
//     (see namespace `vm::k`).
//
// Shared kernel root entries (0..127, 256, and 508) freeze when
// `vm::k::init()` returns; the system process runs directly on
// `vm::k::pagetable()`, and additional process roots created via
// `vm::create_process_pagetable()` copy those frozen entries verbatim while
// keeping entries 128..255 private and zero-initialized.
namespace vm {

// Result of translating a virtual byte address through an Sv39 page table.
struct Translation {
    Paddr pa = null_paddr();
    uint64_t page_size = 0;
    uint64_t perm = 0;

    // Bytes remaining from `pa` to the end of the translated leaf page.
    [[nodiscard]] constexpr uint64_t remaining() const noexcept {
        return page_size - (to_uint64(pa) & (page_size - 1));
    }

    [[nodiscard]] constexpr bool operator== (const Translation&) const noexcept = default;
};

struct map_stats {
    size_t leaf_1g = 0;
    size_t leaf_2m = 0;
    size_t leaf_4k = 0;
    size_t tables_allocated = 0;
};

// Encode the Sv39 `satp` CSR value for root page table `pagetable`.
[[nodiscard]] constexpr uint64_t make_satp(Paddr pagetable) noexcept {
    return riscv::csr::satp::MODE_SV39 | (to_uint64(pagetable) >> riscv::PGSHIFT);
}

// Load root `pagetable` into this hart's `satp` and execute sfence.vma.
void enable(Paddr pagetable) noexcept;

// Switch this hart's active Sv39 root page table to a pre-encoded `satp_value`
// (built via `make_satp()`), bracketing the CSR write with `sfence.vma` so
// prior translations retire and no stale TLB entry survives the switch.
void switch_satp(uint64_t satp_value) noexcept;

struct ProcessPageTableDeleter {
    // Defined in vm.cc so callers only destroy process page tables through
    // `UniquePageTable` (asserts `satp != make_satp(root_pa)`).
    void operator() (Paddr root_pa) const noexcept;
};

using UniquePageTable = UniqueResource<Paddr, ProcessPageTableDeleter>;
static_assert(sizeof(UniquePageTable) == sizeof(Paddr));

// Allocate a root page table for an additional process after `vm::k::init()`:
// copies all frozen shared kernel root entries (direct map, heap arenas, and
// shared kernel-stack window) from `vm::k::pagetable()` and zero-initializes
// user entries 128..255. Returns an owning handle to an inactive root table;
// panics on OOM.
[[nodiscard]] UniquePageTable create_process_pagetable() noexcept;

// Cross-privilege copy helpers translate through the process page table and
// copy via the kernel direct map rather than setting sstatus.SUM, so accidental
// direct dereference of user pointers from supervisor mode still faults.

// Copy `size` bytes from user virtual address `src_va` in `root_pa` into kernel
// buffer `dst`, checking `PTE_U | PTE_R` on every page crossed. Returns false
// on any invalid address or permission failure (earlier bytes may be written).
[[nodiscard]] bool copy_from_user(Paddr root_pa, void* dst, Vaddr src_va, size_t size) noexcept;

// Copy `size` bytes from kernel buffer `src` into user virtual address `dst_va`
// in `root_pa`, checking `PTE_U | PTE_R | PTE_W` on every page crossed. Returns
// false on any invalid address or permission failure (earlier bytes may be
// written; call `vm::u::is_mapped()` first when all-or-nothing is required).
[[nodiscard]] bool copy_to_user(Paddr root_pa, Vaddr dst_va, const void* src, size_t size) noexcept;

// Kernel virtual address-space layout and shared kernel page-table management.
namespace k {

// Direct-map offset (currently identity mapped) and physical coverage bound
// [DIRECT_MAP_BASE, DIRECT_MAP_END) = [0, 2^37) (128 GiB, root entries 0..127).
constexpr uint64_t PAGE_OFFSET = 0;
constexpr uint64_t DIRECT_MAP_SIZE = 1ull << 37;
constexpr Paddr DIRECT_MAP_BASE = paddr(0);
constexpr Paddr DIRECT_MAP_END = paddr(DIRECT_MAP_SIZE);

[[nodiscard]] constexpr Vaddr p2v(Paddr address) noexcept {
    return vaddr(to_uint64(address) + PAGE_OFFSET);
}

// Valid only for direct-map addresses (not high-window heap or kstack Vaddrs).
[[nodiscard]] constexpr Paddr v2p(Vaddr address) noexcept {
    return paddr(to_uint64(address) - PAGE_OFFSET);
}

// Shared kernel-stack window at Sv39 root entry 508 (1 GiB, one level-2 entry).
// Slots grow downward from STACK_TOP: each slot has STACK_SIZE mapped RW/NX
// bytes above an unmapped STACK_GUARD_SIZE guard page, giving every thread a
// globally unique kernel stack address across all harts and processes.
constexpr Vaddr STACK_WINDOW_BASE = vaddr(0xffff'ffff'0000'0000ull);
constexpr uint64_t STACK_WINDOW_SIZE = riscv::sv39::PGSIZE_1G;

#ifndef SEELE_KSTACK_SIZE
#error "SEELE_KSTACK_SIZE is not defined: build the kernel through CMake (see CMakeLists.txt)"
#endif
constexpr uint64_t STACK_SIZE = SEELE_KSTACK_SIZE;

constexpr uint64_t STACK_GUARD_SIZE = riscv::PGSIZE;
constexpr uint64_t STACK_SLOT_SIZE = STACK_SIZE + STACK_GUARD_SIZE;
constexpr uint64_t STACK_MAX_THREADS = STACK_WINDOW_SIZE / STACK_SLOT_SIZE;

// One past the window, and the lowest mapped address of slot 0.
constexpr Vaddr STACK_TOP = STACK_WINDOW_BASE + STACK_WINDOW_SIZE;
constexpr Vaddr STACK_BASE = STACK_TOP - STACK_SIZE;

// Top (one past highest mapped byte) and base (lowest mapped byte) of thread
// slot `index`.
[[nodiscard]] constexpr Vaddr stack_slot_top(uint64_t index) noexcept {
    return STACK_TOP - index * STACK_SLOT_SIZE;
}

[[nodiscard]] constexpr Vaddr stack_slot_base(uint64_t index) noexcept {
    return stack_slot_top(index) - STACK_SIZE;
}

// Kernel heap window at the start of Sv39's high canonical half: 12 fixed
// 64 MiB arenas (matching heap::CLASS_COUNT) packed inside Sv39 root entry
// 256 (1 GiB), mapped on demand so free() can derive the class directly from
// the address while reserving only one L1 page table.
constexpr Vaddr HEAP_BASE = vaddr(~(riscv::sv39::HALF_SIZE - 1));
constexpr uint64_t HEAP_ARENA_SIZE = 64ull * 1024 * 1024;  // 64 MiB per class (16 fit in 1 GiB)
constexpr uint64_t HEAP_ARENA_COUNT = 12;                  // matches heap::CLASS_COUNT

// Base address of heap arena `index` (index == HEAP_ARENA_COUNT gives the end).
[[nodiscard]] constexpr Vaddr heap_arena(uint64_t index) noexcept {
    return HEAP_BASE + index * HEAP_ARENA_SIZE;
}

// Build the shared kernel root page table once on the boot hart after
// phymem::init(), while paging is still off. Maps the kernel image (W^X) and
// boot stacks, subtracts them plus physical page 0 and `memory.no_map()` from
// the normalized RAM/reserved/MMIO union, greedily maps the remainder using
// 1 GiB / 2 MiB / 4 KiB leaves, and reserves empty level-1 tables for all heap
// arenas and the shared kernel-stack window so shared root entries freeze on
// return. Panics on OOM.
void init(const platform::MemoryMap& memory, std::span<const platform::Device> devices);

// Physical address of the shared kernel root page table built by `init()`.
// Serves directly as the system process's page table and as the parent template
// copied by `vm::create_process_pagetable()`.
[[nodiscard]] Paddr pagetable() noexcept;

// Leaf and intermediate-table statistics recorded while building the direct map
// in `vm::k::init()`.
[[nodiscard]] const map_stats& direct_map_stats() noexcept;

// Runtime counters for dynamic kernel mappings and live guarded kernel stacks.
struct runtime_stats {
    // Physical 4 KiB pages permanently mapped into shared kernel subtrees after
    // `vm::k::init()` via `vm::k::map()` and fresh `alloc_stack()` slots,
    // including intermediate kernel page tables allocated for those mappings.
    size_t permanent_pages = 0;
    // Number of guarded kernel stacks currently checked out (not in free list).
    size_t live_kstacks = 0;
};

// Capture current permanent kernel page growth and live kernel-stack count.
[[nodiscard]] runtime_stats stats() noexcept;

struct StackDeleter {
    // Returns a mapped slot base to the free list without unmapping its pages
    // (preserving guard pages and avoiding cross-hart TLB shootdowns).
    void operator() (Vaddr base) const noexcept;
};

using UniqueStack = UniqueResource<Vaddr, StackDeleter>;
static_assert(sizeof(UniqueStack) == sizeof(Vaddr));

// Allocate or recycle a guarded `STACK_SIZE` kernel stack slot in the shared
// root-508 window, returning an owning handle to its lowest mapped byte
// (`base`; stack top is `base + STACK_SIZE`). Allocates backing physical memory
// greedily from buddy (degrading to smaller blocks on fragmentation or
// non-power-of-two `STACK_SIZE`) and maps the slot under one page-table lock
// acquisition and TLB flush. Requires `vm::enable()` on the calling hart; safe
// to call concurrently across harts. Returns an empty handle on physical OOM or
// slot exhaustion; panics on kernel page-table OOM.
[[nodiscard]] UniqueStack alloc_stack() noexcept;

// Runtime RW/NX mapping of a `phymem::UniquePage` block (4 KiB or larger; uses
// 2 MiB leaves when size and alignment permit) into a pre-reserved kernel root
// subtree (used by mm/heap.cc and runtime kernel mappings), serialized by the
// kernel page-table lock with local TLB flush. Takes ownership of `block`;
// panics on invalid range or kernel page-table OOM.
void map(Vaddr va, phymem::UniquePage block) noexcept;

// Translate a kernel virtual byte address in the shared kernel page table
// (direct map, heap arenas, or shared kernel-stack window), requiring a valid
// supervisor leaf (`PTE_V | required_perm`, with `PTE_U == 0`). Frozen
// direct-map entries (root 0..127) take a lock-free fast path; dynamic high
// subtrees acquire the kernel page-table lock. Returns `std::nullopt` for
// non-canonical addresses, user addresses, unmapped pages, or missing
// permission bits.
[[nodiscard]] std::optional<Translation> translate(Vaddr va, uint64_t required_perm) noexcept;

}  // namespace k

// Per-process user virtual address space occupying Sv39 root entries 128..255
// ([BASE, TOP), 128 GiB). Completely disjoint from the kernel direct map
// (0..127), heap (256), and shared kstack window (508), so every user
// process owns its own private subtrees under entries 128..255.
namespace u {

constexpr Vaddr BASE = vaddr(0x0000'0020'0000'0000ull);
constexpr Vaddr TOP = vaddr(0x0000'0040'0000'0000ull);

// Initial user stack at the top of user space, bracketed by one unmapped page
// above (at TOP - PGSIZE) and one unmapped guard page below.
constexpr uint64_t STACK_SIZE = 4 * riscv::PGSIZE;
constexpr uint64_t STACK_GUARD_SIZE = riscv::PGSIZE;
constexpr Vaddr STACK_TOP = TOP - riscv::PGSIZE;
constexpr Vaddr STACK_BASE = STACK_TOP - STACK_SIZE;

// Exclusive upper bound for ELF PT_LOAD segments (below the stack guard page).
constexpr Vaddr LOAD_LIMIT = STACK_BASE - STACK_GUARD_SIZE;

// True when [va, va + size) does not overflow and lies inside [BASE, TOP).
[[nodiscard]] constexpr bool contains(Vaddr va, uint64_t size) noexcept {
    return range_fits(va, size) && va >= BASE && range_end(va, size) <= TOP;
}

// Map one 4 KiB page `va` -> `page` into a private user process root table with
// `perm | PTE_U`. Panics if `root_pa` is the kernel root, misaligned, out of
// [BASE, TOP), already mapped, empty, or `page.size() != riscv::PGSIZE`. Takes
// ownership of `page` (reclaimed later by `destroy_mappings()`); on page-table
// OOM, returns `false` and automatically returns `page` to `phymem`.
[[nodiscard]] bool map(Paddr root_pa, Vaddr va, phymem::UniquePage page, uint64_t perm) noexcept;

// Translate a user virtual byte address in `root_pa`, requiring a valid leaf
// with `PTE_U | required_perm`. Returns `std::nullopt` if out of range,
// unmapped, or missing any required permission bit.
[[nodiscard]] std::optional<Translation> translate(Paddr root_pa,
                                                   Vaddr va,
                                                   uint64_t required_perm) noexcept;

// Verify that every page covering [va, va + size) is inside user space and
// mapped with `PTE_U | required_perm`.
[[nodiscard]] bool is_mapped(Paddr root_pa, Vaddr va, size_t size, uint64_t required_perm) noexcept;

// Free all user leaf physical pages and private intermediate page tables under
// root entries 128..255, leaving shared kernel root entries untouched. Caller
// must ensure no hart is actively translating through `root_pa`.
void destroy_mappings(Paddr root_pa) noexcept;

}  // namespace u

}  // namespace vm
