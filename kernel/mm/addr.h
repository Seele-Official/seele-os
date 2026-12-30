#pragma once

// Strong physical (Paddr) and virtual (Vaddr) address types, plus
// address-space-neutral alignment and half-open range helpers.
//
// Paddr and Vaddr are distinct even while the direct map is identity: every
// integer/pointer crossing is explicit, and Paddr <-> Vaddr policy lives in
// mm/vm.h (vm::k::p2v / v2p).

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "arch/riscv.h"
#include "util/format.h"
#include "util/range_set.h"

enum class Paddr : uint64_t {};
enum class Vaddr : uint64_t {};

template <typename T>
concept address_like = std::same_as<T, Paddr> || std::same_as<T, Vaddr>;

[[nodiscard]] constexpr Paddr paddr(uint64_t value) noexcept {
    return static_cast<Paddr>(value);
}

[[nodiscard]] constexpr Vaddr vaddr(uint64_t value) noexcept {
    return static_cast<Vaddr>(value);
}

// Pointers name virtual addresses; converting a pointer to a Paddr requires
// vm::k::v2p(), so there is deliberately no paddr(const void*) overload.
[[nodiscard]] inline Vaddr vaddr(const void* value) noexcept {
    return vaddr(reinterpret_cast<uintptr_t>(value));
}

[[nodiscard]] constexpr uint64_t to_uint64(Paddr address) noexcept {
    return static_cast<uint64_t>(address);
}

[[nodiscard]] constexpr uint64_t to_uint64(Vaddr address) noexcept {
    return static_cast<uint64_t>(address);
}

// Format Paddr and Vaddr as fixed-width 16-hex-digit addresses (`{:#018x}`) by
// default, while delegating explicit specs (e.g. `{:#x}`, `{:018X}`, `{:d}`) to
// `formatter<uint64_t>`.
template <address_like Address>
struct formatter<Address> {
    constexpr bool parse(std::string_view spec) noexcept {
        if(spec.empty()) {
            return m_inner.parse("#018x");
        }
        return m_inner.parse(spec);
    }

    constexpr void format(Address value, FormatSink& out) const noexcept {
        m_inner.format(to_uint64(value), out);
    }

private:
    formatter<uint64_t> m_inner{};
};

// Convert a Vaddr back into a pointer. Caller must ensure `address` names
// mapped memory (direct-map alias, kernel image, or high-window slot).
template <typename T>
[[nodiscard]] inline T* to_pointer(Vaddr address) noexcept {
    return reinterpret_cast<T*>(to_uint64(address));
}

// Null physical address sentinel (e.g. phymem::alloc() exhaustion), distinct in
// intent from paddr(0).
[[nodiscard]] constexpr Paddr null_paddr() noexcept {
    return Paddr{};
}

[[nodiscard]] constexpr bool is_null(Paddr address) noexcept {
    return to_uint64(address) == 0;
}

// Address +/- byte offset (wraps modulo 2^64; use range_end() for saturated
// range upper bounds). Adding two addresses is intentionally disallowed.
[[nodiscard]] constexpr Paddr operator+ (Paddr address, uint64_t offset) noexcept {
    return paddr(to_uint64(address) + offset);
}

[[nodiscard]] constexpr Paddr operator- (Paddr address, uint64_t offset) noexcept {
    return paddr(to_uint64(address) - offset);
}

[[nodiscard]] constexpr Vaddr operator+ (Vaddr address, uint64_t offset) noexcept {
    return vaddr(to_uint64(address) + offset);
}

[[nodiscard]] constexpr Vaddr operator- (Vaddr address, uint64_t offset) noexcept {
    return vaddr(to_uint64(address) - offset);
}

// Byte distance between two addresses of the same kind; caller guarantees a >= b.
template <address_like Address>
[[nodiscard]] constexpr uint64_t operator- (Address a, Address b) noexcept {
    return to_uint64(a) - to_uint64(b);
}

template <address_like Address>
constexpr Address& operator-= (Address& address, uint64_t offset) noexcept {
    address = address - offset;
    return address;
}

template <address_like Address>
constexpr Address& operator+= (Address& address, uint64_t offset) noexcept {
    address = address + offset;
    return address;
}

// ---------------------------------------------------------------------------
// Page alignment
// ---------------------------------------------------------------------------

// Round to a riscv::PGSIZE boundary. align_up() wraps to 0 past UINT64_MAX;
// callers handling untrusted ranges must check for wrap.
template <address_like Address>
[[nodiscard]] constexpr Address align_up(Address address) noexcept {
    return static_cast<Address>((to_uint64(address) + riscv::PGOFFSET_MASK) &
                                ~riscv::PGOFFSET_MASK);
}

template <address_like Address>
[[nodiscard]] constexpr Address align_down(Address address) noexcept {
    return static_cast<Address>(to_uint64(address) & ~riscv::PGOFFSET_MASK);
}

[[nodiscard]] constexpr bool is_page_multiple(uint64_t size) noexcept {
    return (size & riscv::PGOFFSET_MASK) == 0;
}

template <address_like Address>
[[nodiscard]] constexpr bool is_page_aligned(Address address) noexcept {
    return is_page_multiple(to_uint64(address));
}

// ---------------------------------------------------------------------------
// Half-open byte ranges [base, base + size)
// ---------------------------------------------------------------------------

template <address_like Address>
using addr_range = value_range<Address>;

using phys_range = addr_range<Paddr>;
using virt_range = addr_range<Vaddr>;

template <std::size_t Capacity>
using PhysRangeSet = RangeSet<Paddr, Capacity>;

template <std::size_t Capacity>
using VirtRangeSet = RangeSet<Vaddr, Capacity>;

static_assert(std::is_trivially_destructible_v<PhysRangeSet<1>>,
              "PhysRangeSet must be trivially destructible for static kernel storage");

// True when page [page, page + PGSIZE) overlaps [begin, begin + size).
// `page` must be page aligned; `size == 0` overlaps nothing.
template <address_like Address>
[[nodiscard]] constexpr bool page_overlaps(Address page, Address begin, uint64_t size) noexcept {
    return ranges_overlap(page, range_end(page, riscv::PGSIZE), begin, range_end(begin, size));
}

// Expand [base, base + size) outward to whole page boundaries, saturating the
// upper bound at UINT64_MAX instead of wrapping. Zero-sized and
// saturated-to-empty ranges (`range_end(base, size) <= base`, i.e.
// `base == UINT64_MAX`) stay zero-sized at `align_down(base)`.
template <address_like Address>
[[nodiscard]] constexpr addr_range<Address> page_aligned_cover(Address base,
                                                               uint64_t size) noexcept {
    const Address lo = align_down(base);
    const Address end = range_end(base, size);
    if(size == 0 || end <= base) {
        return addr_range<Address>{lo, 0};
    }
    const Address hi = to_uint64(end) > UINT64_MAX - riscv::PGOFFSET_MASK
                           ? static_cast<Address>(UINT64_MAX)
                           : align_up(end);
    return addr_range<Address>{lo, hi - lo};
}
