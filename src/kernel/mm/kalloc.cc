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
#include "mm/buddy.h"
#include "mm/vm.h"

namespace phymem {
namespace {

static_assert(MIN_SIZE == detail::order_size(0), "MIN_SIZE must match buddy order 0");
static_assert(MAX_SIZE == detail::order_size(detail::MAX_ORDER),
              "MAX_SIZE must match buddy MAX_ORDER");

constexpr size_t MAX_ZONES = platform::MAX_REGIONS;
// Reserved ranges + kernel image + boot stack + page 0 + per-zone bitmaps.
constexpr size_t MAX_EXCLUDED = platform::MAX_REGIONS + 3 + MAX_ZONES;

[[nodiscard]] constexpr uint64_t to_pfn(Paddr address) noexcept {
    return to_uint64(address) >> riscv::PGSHIFT;
}

// Map a validated byte request (`size <= MAX_SIZE`) to its buddy order without
// emitting libgcc bit-scan helpers on rv64 without Zbb.
[[nodiscard]] constexpr size_t size_to_order(size_t size) noexcept {
    size_t order = 0;
    while(order < detail::MAX_ORDER && detail::order_size(order) < size) {
        ++order;
    }
    return order;
}

[[nodiscard]] constexpr phys_range page_aligned_cover(Paddr base, uint64_t size) noexcept {
    const Paddr lo = align_down(base);
    const Paddr end = range_end(base, size);
    const Paddr hi =
        to_uint64(end) > UINT64_MAX - riscv::PGOFFSET_MASK ? paddr(UINT64_MAX) : align_up(end);
    return phys_range{lo, hi - lo};
}

class Allocator {
public:
    constexpr Allocator() noexcept = default;

    void reset() noexcept {
        m_zone_count = 0;
    }

    [[nodiscard]] detail::BuddyZone& add_zone() noexcept {
        SEELE_ASSERT(m_zone_count < MAX_ZONES, "phymem: zone count exceeds MAX_ZONES");
        return m_zones[m_zone_count++];
    }

    [[nodiscard]] Paddr alloc(size_t order) noexcept {
        LockGuard guard{m_lock};
        for(size_t i = 0; i < m_zone_count; ++i) {
            const Paddr page = m_zones[i].alloc(order);
            if(!is_null(page)) {
                return page;
            }
        }
        return null_paddr();
    }

    void free(Paddr page, size_t order) noexcept {
        LockGuard guard{m_lock};
        detail::BuddyZone* target = find_zone(page);
        SEELE_ASSERT(target != nullptr, "free: {:#x} is not a page of any zone", page);
        target->free(page, order);
    }

    [[nodiscard]] size_t free_pages() noexcept {
        LockGuard guard{m_lock};
        size_t total = 0;
        for(size_t i = 0; i < m_zone_count; ++i) {
            total += m_zones[i].free_pages();
        }
        return total;
    }

private:
    [[nodiscard]] detail::BuddyZone* find_zone(Paddr page) noexcept {
        for(size_t i = 0; i < m_zone_count; ++i) {
            if(m_zones[i].contains(page)) {
                return &m_zones[i];
            }
        }
        return nullptr;
    }

    Spinlock m_lock{};
    detail::BuddyZone m_zones[MAX_ZONES]{};
    size_t m_zone_count = 0;
};

constinit Allocator g_allocator{};

// Permanent exclusion metadata populated once in init() and read lock-free on
// free() before taking the allocator lock.
phys_range g_reserved[platform::MAX_REGIONS]{};
size_t g_reserved_count = 0;

phys_range g_bitmap_ranges[MAX_ZONES]{};
size_t g_bitmap_range_count = 0;

Paddr g_kernel_start = null_paddr();
Paddr g_kernel_end = null_paddr();

// True when [begin, begin + size) intersects any range in `ranges`.
[[nodiscard]] bool overlaps_any(Paddr begin,
                                uint64_t size,
                                std::span<const phys_range> ranges) noexcept {
    const Paddr end = range_end(begin, size);
    for(const phys_range& range: ranges) {
        if(ranges_overlap(begin, end, range.base, range_end(range.base, range.size))) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr uint64_t align_up_page_size(uint64_t size) noexcept {
    SEELE_ASSERT(size <= UINT64_MAX - riscv::PGOFFSET_MASK,
                 "phymem: byte size {:#x} overflows page rounding",
                 size);
    return (size + riscv::PGOFFSET_MASK) & ~riscv::PGOFFSET_MASK;
}

[[nodiscard]] constexpr bool is_valid_block_size(std::size_t size) noexcept {
    return size >= MIN_SIZE && size <= MAX_SIZE && (size & (size - 1)) == 0;
}

struct bank_range {
    Paddr first;  // page aligned, inclusive
    Paddr last;   // page aligned, exclusive
};

}  // namespace

UniquePage alloc(std::size_t size) noexcept {
    SEELE_ASSERT(size <= MAX_SIZE, "phymem: alloc {} bytes exceeds MAX_SIZE ({})", size, MAX_SIZE);
    const size_t order = size_to_order(size);
    const Paddr addr = g_allocator.alloc(order);
    if(is_null(addr)) {
        return {};
    }
    return UniquePage{
        PageBlock{addr, static_cast<std::size_t>(detail::order_size(order))}
    };
}

void free(PageBlock block) noexcept {
    // Reject bad blocks before acquiring the allocator lock. Every violated
    // precondition stops the kernel in every build so bugs cannot corrupt the
    // free lists or overwrite kernel/reserved/bitmap memory.
    SEELE_ASSERT(!is_null(block.addr) && is_page_aligned(block.addr),
                 "free: misaligned address or null page {:#x}",
                 block.addr);
    SEELE_ASSERT(is_valid_block_size(block.size),
                 "free: invalid block size {} for {:#x}",
                 block.size,
                 block.addr);
    SEELE_ASSERT((to_uint64(block.addr) & (block.size - 1)) == 0,
                 "free: block {:#x} is not aligned to size {:#x}",
                 block.addr,
                 block.size);
    SEELE_ASSERT(range_fits(block.addr, block.size),
                 "free: block {:#x}+{:#x} overflows address space",
                 block.addr,
                 block.size);

    const Paddr block_end = range_end(block.addr, block.size);
    SEELE_ASSERT(!ranges_overlap(block.addr, block_end, g_kernel_start, g_kernel_end),
                 "free: block {:#x}+{:#x} overlaps the kernel image",
                 block.addr,
                 block.size);
    SEELE_ASSERT(!overlaps_any(block.addr, block.size, std::span{g_reserved, g_reserved_count}),
                 "free: block {:#x}+{:#x} overlaps a reserved region",
                 block.addr,
                 block.size);
    SEELE_ASSERT(
        !overlaps_any(block.addr, block.size, std::span{g_bitmap_ranges, g_bitmap_range_count}),
        "free: block {:#x}+{:#x} overlaps buddy bitmap storage",
        block.addr,
        block.size);

    g_allocator.free(block.addr, size_to_order(block.size));
}

std::size_t free_pages() noexcept {
    return g_allocator.free_pages();
}

void init(const platform::MemoryMap& memory) noexcept {
    // Linker symbols live in the kernel's address space; convert to physical
    // once so all range arithmetic shares one space.
    g_kernel_start = vm::k::v2p(vaddr(linker::IMAGE.start));
    g_kernel_end = vm::k::v2p(vaddr(linker::IMAGE.end));

    // Boot stacks remain in use during init() and are freed page by page when
    // each hart enters idle().
    const Paddr stack_start = vm::k::v2p(vaddr(linker::BOOT_STACK.start));
    const Paddr stack_end = vm::k::v2p(vaddr(linker::BOOT_STACK.end));

    g_reserved_count = 0;
    for(const phys_range& range: memory.reserved()) {
        SEELE_ASSERT(g_reserved_count < platform::MAX_REGIONS,
                     "phymem: reserved region count exceeds MAX_REGIONS ({})",
                     platform::MAX_REGIONS);
        g_reserved[g_reserved_count++] = range;
    }
    const std::span<const phys_range> reserved{g_reserved, g_reserved_count};

    // Build a normalized list of page-aligned excluded spans: reserved regions
    // (rounded outward so any partially overlapped page is dropped whole), the
    // kernel image, boot stacks, and physical page 0.
    phys_range excluded[MAX_EXCLUDED]{};
    size_t excluded_count = 0;

    phys_range reserved_covered[platform::MAX_REGIONS]{};
    size_t reserved_covered_count = 0;
    for(const phys_range& range: reserved) {
        if(range.size == 0) {
            continue;
        }
        const phys_range covered = page_aligned_cover(range.base, range.size);
        reserved_covered[reserved_covered_count++] = covered;
        SEELE_ASSERT(excluded_count < MAX_EXCLUDED);
        excluded[excluded_count++] = covered;
    }
    reserved_covered_count = normalize_ranges(std::span{reserved_covered, reserved_covered_count});
    if(g_kernel_start < g_kernel_end) {
        SEELE_ASSERT(excluded_count < MAX_EXCLUDED);
        excluded[excluded_count++] =
            page_aligned_cover(g_kernel_start, g_kernel_end - g_kernel_start);
    }
    if(stack_start < stack_end) {
        SEELE_ASSERT(excluded_count < MAX_EXCLUDED);
        excluded[excluded_count++] = page_aligned_cover(stack_start, stack_end - stack_start);
    }
    // null_paddr() is the alloc() exhaustion sentinel, so physical page 0 is
    // never handed out.
    SEELE_ASSERT(excluded_count < MAX_EXCLUDED);
    excluded[excluded_count++] = phys_range{paddr(0), riscv::PGSIZE};

    excluded_count = normalize_ranges(std::span{excluded, excluded_count});

    // Collect valid direct-mapped banks that hold at least one clean page or
    // overlap the boot stack pool (so idle() can free its stack into a zone).
    bank_range banks[MAX_ZONES]{};
    size_t bank_count = 0;
    size_t reserved_pages = 0;

    for(const phys_range& region: memory.usable()) {
        if(region.size == 0 || !range_fits(region.base, region.size)) {
            continue;
        }

        const Paddr first = align_up(region.base);
        Paddr last = align_down(range_end(region.base, region.size));
        if(first < region.base) {
            continue;
        }

        if(last > vm::k::DIRECT_MAP_END) {
            LOG_WARN("phymem: region {}+{:#018x} is past the direct map, dropping tail",
                     region.base,
                     region.size);
            last = vm::k::DIRECT_MAP_END;
        }
        if(first >= last) {
            continue;
        }

        for(const phys_range& r: std::span{reserved_covered, reserved_covered_count}) {
            const Paddr r_first = r.base;
            const Paddr r_last = range_end(r.base, r.size);
            const Paddr lo = r_first > first ? r_first : first;
            const Paddr hi = r_last < last ? r_last : last;
            if(lo < hi) {
                reserved_pages += static_cast<size_t>((hi - lo) >> riscv::PGSHIFT);
            }
        }

        bool has_clean = false;
        for_each_subtracted_range(first,
                                  last,
                                  std::span{excluded, excluded_count},
                                  [&has_clean](const phys_range&) noexcept { has_clean = true; });
        const bool has_stack = ranges_overlap(first, last, stack_start, stack_end);
        if(!has_clean && !has_stack) {
            continue;
        }

        SEELE_ASSERT(bank_count < MAX_ZONES, "phymem: usable bank count exceeds MAX_ZONES");
        banks[bank_count++] = bank_range{first, last};
    }

    // Carve contiguous bitmap pages for each bank (preferring the bank itself,
    // falling back to any other bank with enough contiguous clean pages).
    phys_range bank_bitmaps[MAX_ZONES]{};
    g_bitmap_range_count = 0;
    size_t bitmap_pages = 0;

    for(size_t i = 0; i < bank_count; ++i) {
        const size_t raw_bytes =
            detail::BuddyZone::bitmap_bytes(to_pfn(banks[i].first), to_pfn(banks[i].last));
        const uint64_t raw_aligned = align_up_page_size(static_cast<uint64_t>(raw_bytes));
        const uint64_t carve_bytes = raw_aligned < riscv::PGSIZE ? riscv::PGSIZE : raw_aligned;

        auto try_carve = [&](size_t bank_idx) noexcept -> Paddr {
            Paddr found = null_paddr();
            for_each_subtracted_range(banks[bank_idx].first,
                                      banks[bank_idx].last,
                                      std::span{excluded, excluded_count},
                                      [&](const phys_range& span) noexcept {
                                          if(is_null(found) && span.size >= carve_bytes) {
                                              found = span.base;
                                          }
                                      });
            return found;
        };

        Paddr carved = try_carve(i);
        if(is_null(carved)) {
            for(size_t j = 0; j < bank_count && is_null(carved); ++j) {
                if(j != i) {
                    carved = try_carve(j);
                }
            }
        }
        if(is_null(carved)) {
            SEELE_PANIC("phymem: unable to carve {} bytes for zone {} bitmap", carve_bytes, i);
        }

        const phys_range bitmap_range{carved, carve_bytes};
        bank_bitmaps[i] = bitmap_range;
        g_bitmap_ranges[g_bitmap_range_count++] = bitmap_range;
        bitmap_pages += static_cast<size_t>(carve_bytes >> riscv::PGSHIFT);

        SEELE_ASSERT(excluded_count < MAX_EXCLUDED);
        excluded[excluded_count++] = bitmap_range;
        excluded_count = normalize_ranges(std::span{excluded, excluded_count});
    }

    g_allocator.reset();
    size_t page_count = 0;
    const std::span<const phys_range> final_excluded{excluded, excluded_count};

    for(size_t i = 0; i < bank_count; ++i) {
        const bank_range& bank = banks[i];
        const uint64_t first_pfn = to_pfn(bank.first);
        const uint64_t last_pfn = to_pfn(bank.last);

        auto* mem_base = to_pointer<std::byte>(vm::k::p2v(bank.first));
        auto* bitmap_ptr = to_pointer<uint64_t>(vm::k::p2v(bank_bitmaps[i].base));
        const size_t bitmap_word_count =
            static_cast<size_t>(bank_bitmaps[i].size / sizeof(uint64_t));

        detail::BuddyZone& zone = g_allocator.add_zone();
        zone.init(first_pfn, last_pfn, mem_base, std::span{bitmap_ptr, bitmap_word_count});

        for_each_subtracted_range(bank.first,
                                  bank.last,
                                  final_excluded,
                                  [&zone](const phys_range& span) noexcept {
                                      zone.add_free_range(to_pfn(span.base),
                                                          to_pfn(range_end(span.base, span.size)));
                                  });

        page_count += zone.free_pages();
    }

    LOG_DEBUG("phymem: {} pages free across {} zone(s), {} bitmap pages, {} reserved pages",
              page_count,
              bank_count,
              bitmap_pages,
              reserved_pages);
}

}  // namespace phymem
