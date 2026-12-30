#pragma once

// Physical page allocator.
//
// Manages contiguous power-of-two multiples of `riscv::PGSIZE` from `MIN_SIZE`
// (4 KiB) up to `MAX_SIZE` (4 MiB). Callers request byte sizes via `alloc()`
// and receive a `UniquePage` carrying the allocated `PageBlock { addr, size }`,
// releasing blocks via RAII or `free(PageBlock)`.
//
// Internally each usable RAM bank from `platform::MemoryMap` forms a buddy
// zone with a compact per-zone `is_free` bitmap excluded from allocation and
// freeing; free-list links live inside the free pages via their direct-map
// aliases.

#include <cstddef>

#include "arch/riscv.h"
#include "boot/stack.h"
#include "mm/addr.h"
#include "platform/platform.h"
#include "util/assert.h"
#include "util/unique_resource.h"

namespace phymem {

// Smallest and largest allocation size served by phymem; larger requests panic
// in alloc().
constexpr std::size_t MIN_SIZE = riscv::PGSIZE;
constexpr std::size_t MAX_SIZE = riscv::PGSIZE << 10;

// Rounded allocation size: clamp `size` up to `MIN_SIZE` and round up to a
// power-of-two multiple of `PGSIZE`. Panics if `size > MAX_SIZE`. Written with
// a loop instead of std::bit_ceil() to avoid libgcc's __clzdi2 on rv64 without
// Zbb.
[[nodiscard]] constexpr std::size_t allocation_size(std::size_t size) noexcept {
    SEELE_ASSERT(size <= MAX_SIZE,
                 "phymem: allocation_size {} bytes exceeds MAX_SIZE ({})",
                 size,
                 MAX_SIZE);
    std::size_t rounded = MIN_SIZE;
    while(rounded < size) {
        rounded <<= 1;
    }
    return rounded;
}

static_assert(allocation_size(0) == MIN_SIZE);
static_assert(allocation_size(1) == MIN_SIZE);
static_assert(allocation_size(riscv::PGSIZE) == MIN_SIZE);
static_assert(allocation_size(riscv::PGSIZE + 1) == MIN_SIZE * 2);
static_assert(allocation_size(riscv::PGSIZE * 3) == MIN_SIZE * 4);
static_assert(allocation_size(MAX_SIZE) == MAX_SIZE);

// Build the physical allocator from `memory.usable()`, excluding every range in
// `memory.reserved()`, the kernel image (`[_start, _end)`), the first
// `reserved_boot_stacks` slots of the boot stack pool (`.stack`, freed later
// page by page by each hart's idle thread; remaining secondary slots enter the
// free pool immediately), physical page 0, and the pages carved for allocator
// metadata.
//
// Must be called exactly once before alloc()/free(), while only one hart is
// running. Callers must guarantee no active or booting hart uses a boot-stack
// slot at or above `reserved_boot_stacks`. Partial pages at unaligned region
// ends are dropped; any page overlapping a reserved range is excluded whole.
void init(const platform::MemoryMap& memory,
          std::size_t reserved_boot_stacks = boot::STACK_COUNT) noexcept;

// Owned descriptor for a contiguous power-of-two physical block returned by
// `phymem::alloc()` or transferred via `UniquePage::release()`.
struct PageBlock {
    Paddr addr = null_paddr();
    std::size_t size = 0;

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return !is_null(addr) && size != 0;
    }

    [[nodiscard]] constexpr bool operator== (const PageBlock&) const noexcept = default;
};

// Return a block obtained from alloc() to the allocator. The allocator writes
// free-list links into the block's first page, so the caller must not use the
// block after this call.
//
// `block.addr` must be non-zero, aligned to `block.size`, inside a single
// managed zone, and disjoint from the kernel image, reserved regions, and
// allocator metadata. `block.size` must be a power-of-two multiple of
// `MIN_SIZE` up to `MAX_SIZE`. Double-free, misaligned/interior free, and
// freeing excluded addresses panic (`SEELE_ASSERT`) in every build.
void free(PageBlock block) noexcept;

struct PageDeleter {
    void operator() (PageBlock block) const noexcept {
        free(block);
    }
};

// Move-only RAII handle carrying `{Paddr, size_t}` (16 bytes on rv64) so
// callers such as `vm::k::map()` know the block size without locking or
// querying the buddy bitmap.
class UniquePage {
public:
    constexpr UniquePage() noexcept = default;

    constexpr explicit UniquePage(PageBlock block) noexcept : m_inner(validate_block(block)) {}

    UniquePage(UniquePage&&) noexcept = default;
    UniquePage& operator= (UniquePage&&) noexcept = default;
    UniquePage(const UniquePage&) = delete;
    UniquePage& operator= (const UniquePage&) = delete;
    ~UniquePage() noexcept = default;

    [[nodiscard]] constexpr Paddr get() const noexcept {
        return m_inner.get().addr;
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return m_inner.get().size;
    }

    [[nodiscard]] constexpr const PageBlock& block() const noexcept {
        return m_inner.get();
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return static_cast<bool>(m_inner.get());
    }

    [[nodiscard]] constexpr PageBlock release() noexcept {
        return m_inner.release();
    }

    constexpr void reset(PageBlock next = {}) noexcept {
        m_inner.reset(validate_block(next));
    }

    constexpr void swap(UniquePage& other) noexcept {
        m_inner.swap(other.m_inner);
    }

    friend constexpr void swap(UniquePage& lhs, UniquePage& rhs) noexcept {
        lhs.swap(rhs);
    }

    [[nodiscard]] friend constexpr bool operator== (const UniquePage& lhs,
                                                    const UniquePage& rhs) noexcept {
        return lhs.m_inner == rhs.m_inner;
    }

private:
    [[nodiscard]] static constexpr PageBlock validate_block(PageBlock block) noexcept {
        SEELE_ASSERT(is_null(block.addr) == (block.size == 0),
                     "phymem: half-empty PageBlock addr={:#x} size={}",
                     block.addr,
                     block.size);
        return block;
    }

    UniqueResource<PageBlock, PageDeleter> m_inner{};
};

static_assert(sizeof(UniquePage) == sizeof(PageBlock));

// Allocate a contiguous physical block of at least `size` bytes, rounded up via
// `allocation_size(size)` and naturally aligned to that rounded size.
// Dereference through `vm::k::p2v()`. Returns an empty `UniquePage` when the
// allocator cannot satisfy the request; panics if `size > MAX_SIZE`.
[[nodiscard]] UniquePage alloc(std::size_t size = MIN_SIZE) noexcept;

// Return the total number of currently free 4 KiB pages across all zones.
[[nodiscard]] std::size_t free_pages() noexcept;

}  // namespace phymem
