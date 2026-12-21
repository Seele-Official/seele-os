#include "mm/kalloc.h"

#include <cstddef>
#include <cstdint>
#include <span>

#include "linker.h"
#include "arch/riscv.h"
#include "concurrency/lock_guard.h"
#include "concurrency/spinlock.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "mm/addr.h"
#include "mm/vm.h"

namespace phymem {
namespace {

// A free page stores the link to the next free page in its first bytes. The
// node is an aggregate whose lifetime begins implicitly in the page storage,
// and the
// page alignment of every free page satisfies the pointer's alignment, so the
// link can be written into the page itself, through the page's direct-map
// alias.
struct free_node {
    free_node* next;
};

// The free list stores Paddrs. The links are written through each page's
// direct-map alias, so a page only becomes a free-list node pointer while the
// lock is held and only inside this file.
[[nodiscard]] free_node* node_at(Paddr page) noexcept {
    return to_pointer<free_node>(vm::k::p2v(page));
}

[[nodiscard]] Paddr page_of(const free_node* node) noexcept {
    return vm::k::v2p(vaddr(node));
}

class Allocator {
public:
    // Detach the first page of the free list, or return null_paddr() when it is
    // empty. The guard releases the lock on both paths, so an empty pool cannot
    // leave the allocator locked forever.
    [[nodiscard]] Paddr alloc() noexcept {
        LockGuard guard{m_lock};
        free_node* page = m_free_list;
        if(page != nullptr) {
            m_free_list = page->next;
        }
        return page == nullptr ? null_paddr() : page_of(page);
    }

    // Push one page onto the free list. `page` must already be validated by
    // free() or produced by init().
    void push(Paddr page) noexcept {
        LockGuard guard{m_lock};
        free_node* node = node_at(page);
        node->next = m_free_list;
        m_free_list = node;
    }

private:
    free_node* m_free_list = nullptr;
    Spinlock m_lock{};
};

Allocator g_allocator;

// True when the page [page, page + PGSIZE) intersects [base, base + size) for
// any Reserved region. The end is saturated rather than computed, so a range
// that reaches the top of the address space cannot wrap around.
[[nodiscard]] bool overlaps_reserved(Paddr page, std::span<const phys_range> reserved) noexcept {
    for(const phys_range& range: reserved) {
        if(page_overlaps(page, range.base, range.size)) {
            return true;
        }
    }
    return false;
}

// What init() put into the pool, so free() can reject an address the pool never
// owned. push() writes the free-list link into the page itself, so freeing, say,
// an MMIO base would overwrite a device's registers instead of failing.
struct pool_range {
    Paddr first;  // page aligned, inclusive
    Paddr last;   // page aligned, exclusive
};

constexpr size_t MAX_POOL_RANGES = platform::MAX_REGIONS;

pool_range g_pool[MAX_POOL_RANGES];
size_t g_pool_count = 0;

// Reserved ranges sit inside usable RAM (e.g. the DTB), so the pool ranges
// alone cannot tell their pages apart during free().
phys_range g_reserved[platform::MAX_REGIONS];
size_t g_reserved_count = 0;

Paddr g_kernel_start = null_paddr();
Paddr g_kernel_end = null_paddr();

[[nodiscard]] bool in_pool(Paddr address) noexcept {
    for(const pool_range& range: std::span{g_pool, g_pool_count}) {
        if(range_contains(range.first, range.last, address)) {
            return true;
        }
    }
    return false;
}

}  // namespace

Paddr alloc() noexcept {
    return g_allocator.alloc();
}

void free(Paddr page) noexcept {
    // free() cannot report an error, and silently dropping a bad page would
    // both leak it and hide the caller bug, so every violated precondition stops
    // the kernel in every build. The checks run before taking the allocator
    // lock.
    const uint64_t address = to_uint64(page);
    SEELE_ASSERT(is_page_aligned(page) && (address != 0),
                 "free: misaligned address or null page {:#x}",
                 address);

    // push() writes the free-list link into the page itself, so handing back an
    // address the pool never owned -- an MMIO base, a buffer inside the image, a
    // page the firmware reserved -- would silently overwrite it. These three
    // checks are what "the page must come from alloc()" means in practice.
    SEELE_ASSERT(in_pool(page), "free: {:#x} is not a page of the pool", address);
    SEELE_ASSERT(!range_contains(g_kernel_start, g_kernel_end, page),
                 "free: {:#x} is inside the kernel image",
                 address);
    SEELE_ASSERT(!overlaps_reserved(page, std::span{g_reserved, g_reserved_count}),
                 "free: {:#x} is inside a reserved region",
                 address);

    g_allocator.push(page);
}

void init(const platform::MemoryMap& memory) noexcept {
    // The linker symbols are addresses in the kernel's own address space, not
    // physical addresses, while phys_range::base is physical. Converting the
    // image bounds once here keeps the overlap test in one address space.
    g_kernel_start = vm::k::v2p(vaddr(linker::IMAGE.start));
    g_kernel_end = vm::k::v2p(vaddr(linker::IMAGE.end));

    // The boot stack pool is also in use during init(): skipped here, and
    // freed slice by slice when each hart enters idle().
    const Paddr stack_start = vm::k::v2p(vaddr(linker::BOOT_STACK.start));
    const Paddr stack_end = vm::k::v2p(vaddr(linker::BOOT_STACK.end));

    // Keep the reserved ranges so free() rejects them later. Silently dropping
    // a reserved range could hand out DTB/firmware memory as free RAM.
    g_reserved_count = 0;
    for(const phys_range& range: memory.reserved()) {
        SEELE_ASSERT(g_reserved_count < platform::MAX_REGIONS,
                     "phymem: reserved region count exceeds MAX_REGIONS ({})",
                     platform::MAX_REGIONS);
        g_reserved[g_reserved_count++] = range;
    }
    const std::span<const phys_range> reserved{g_reserved, g_reserved_count};

    size_t page_count = 0;
    size_t reserved_pages = 0;
    g_pool_count = 0;

    for(const phys_range& region: memory.usable()) {
        if(region.size == 0) {
            continue;
        }

        if(!range_fits(region.base, region.size)) {
            continue;
        }

        // Only whole pages can be handed out, so round the region inwards.
        const Paddr first = align_up(region.base);
        Paddr last = align_down(range_end(region.base, region.size));
        if(first < region.base) {
            // align_up() wrapped at the top of the address space.
            continue;
        }

        // The direct map is what makes a page usable: a page at or above its
        // end has no kernel alias, so only the part below it can join the pool.
        if(last > vm::k::DIRECT_MAP_END) {
            LOG_WARN("phymem: region {:#018x}+{:#018x} is past the direct map, dropping tail",
                     to_uint64(region.base),
                     region.size);
            last = vm::k::DIRECT_MAP_END;
        }
        if(first >= last) {
            continue;
        }

        // Record the range free() will accept pages from. It is the whole
        // page-aligned region; the kernel image and reserved pages are rejected
        // separately, because both live inside it.
        SEELE_ASSERT(g_pool_count < MAX_POOL_RANGES);
        g_pool[g_pool_count++] = pool_range{first, last};

        // Both ends are page-aligned here, so `page < last` implies that the
        // whole page [page, page + PGSIZE) lies inside the region.
        for(auto page = first; page < last; page += riscv::PGSIZE) {
            if(range_contains(g_kernel_start, g_kernel_end, page)) {
                continue;
            }
            // Harts are still standing on their boot stacks, so these pages stay
            // out of the pool until each hart frees its own slice after boot.
            if(range_contains(stack_start, stack_end, page)) {
                continue;
            }
            // A page that touches a reserved range in any way is dropped whole:
            // handing out the rest of a page that contains, say, the tail of
            // the DTB would break the strings that point into it.
            if(overlaps_reserved(page, reserved)) {
                ++reserved_pages;
                continue;
            }
            if(is_null(page)) {
                // null_paddr() is the "pool exhausted" sentinel of alloc(), so
                // physical page 0 is never handed out, whatever PAGE_OFFSET is;
                // with today's identity map it is also the null pointer alias.
                // Firmware that puts RAM at 0 loses exactly that one page.
                continue;
            }
            g_allocator.push(page);
            ++page_count;
        }
    }

    LOG_DEBUG("phymem: {} pages free, {} pages inside reserved regions",
              page_count,
              reserved_pages);
}

}  // namespace phymem
