#pragma once

// Small-object kernel heap with one free list and lock per size class across
// five piecewise-linear zones with power-of-two steps (12 classes covering
// [16, 1024] bytes):
//   - (  0,   64]: step  16 ->  16,  32,  48,  64 (4)
//   - ( 64,  128]: step  32 ->  96, 128           (2)
//   - (128,  256]: step  64 -> 192, 256           (2)
//   - (256,  512]: step 128 -> 384, 512           (2)
//   - (512, 1024]: step 256 -> 768, 1024          (2)
// Larger allocations belong to phymem.
//
// Each class owns one 64 MiB arena (vm::k::HEAP_ARENA_SIZE) inside
// vm::k::HEAP_BASE, grown a page at a time on demand and never returned to
// phymem. Objects are carved contiguously across mapped pages with no
// page-tail waste. The class index is encoded in the address's high bits, so
// objects carry no header and free() needs no lookup.
//
// Requires no init() call, but is only usable after phymem::init() and
// vm::enable(). Also backs C++ global operator new/delete in cxx/new.cc
// (throwing forms panic on OOM; nothrow forms return nullptr).

#include <cstddef>

namespace heap {

// Smallest and largest request the heap serves; larger requests panic in alloc().
constexpr std::size_t MIN_SIZE = 16;
constexpr std::size_t MAX_SIZE = 1024;

// Default alignment for plain alloc() (matches alignof(std::max_align_t) on rv64).
constexpr std::size_t DEFAULT_ALIGN = MIN_SIZE;

namespace detail {

// One piecewise-linear region covering (base_size, max_size] with step
// (1 << step_shift) bytes, mapped to class indices starting at base_index.
struct size_zone {
    std::size_t base_size;
    std::size_t max_size;
    std::size_t step_shift;
    std::size_t base_index;
};

inline constexpr size_zone SIZE_ZONES[] = {
    {.base_size = 0,   .max_size = 64,   .step_shift = 4, .base_index = 0 },
    {.base_size = 64,  .max_size = 128,  .step_shift = 5, .base_index = 4 },
    {.base_size = 128, .max_size = 256,  .step_shift = 6, .base_index = 6 },
    {.base_size = 256, .max_size = 512,  .step_shift = 7, .base_index = 8 },
    {.base_size = 512, .max_size = 1024, .step_shift = 8, .base_index = 10},
};

[[nodiscard]] consteval std::size_t zone_class_count(const size_zone& zone) noexcept {
    return (zone.max_size - zone.base_size) >> zone.step_shift;
}

[[nodiscard]] consteval std::size_t total_class_count() noexcept {
    std::size_t total = 0;
    for(const size_zone& zone: SIZE_ZONES) {
        total += zone_class_count(zone);
    }
    return total;
}

[[nodiscard]] consteval bool validate_size_zones() noexcept {
    constexpr std::size_t zone_count = sizeof(SIZE_ZONES) / sizeof(SIZE_ZONES[0]);
    if(zone_count == 0) {
        return false;
    }
    if(SIZE_ZONES[0].base_size != 0 || (std::size_t{1} << SIZE_ZONES[0].step_shift) != MIN_SIZE) {
        return false;
    }

    std::size_t expected_base_size = 0;
    std::size_t expected_base_index = 0;
    std::size_t prev_shift = SIZE_ZONES[0].step_shift;
    for(const size_zone& zone: SIZE_ZONES) {
        const std::size_t step = std::size_t{1} << zone.step_shift;
        if(zone.base_size != expected_base_size || zone.base_size >= zone.max_size ||
           zone.step_shift < prev_shift || zone.base_size % step != 0 ||
           zone.max_size % step != 0 || zone.base_index != expected_base_index) {
            return false;
        }
        expected_base_size = zone.max_size;
        expected_base_index += zone_class_count(zone);
        prev_shift = zone.step_shift;
    }
    return expected_base_size == MAX_SIZE;
}

}  // namespace detail

// Total number of size classes across all zones. Must equal
// vm::k::HEAP_ARENA_COUNT.
constexpr std::size_t CLASS_COUNT = detail::total_class_count();

static_assert(CLASS_COUNT == 12, "five piecewise-linear zones define 12 size classes");
static_assert(detail::validate_size_zones(), "heap size zones must be contiguous and aligned");

// Object size of class `index` (index < CLASS_COUNT).
[[nodiscard]] constexpr std::size_t class_size(std::size_t index) noexcept {
    for(const detail::size_zone& zone: detail::SIZE_ZONES) {
        const std::size_t count = (zone.max_size - zone.base_size) >> zone.step_shift;
        if(index < zone.base_index + count) {
            return zone.base_size + ((index - zone.base_index + 1) << zone.step_shift);
        }
    }
    return MAX_SIZE;
}

// Class index serving `size` (saturates at CLASS_COUNT - 1; alloc() checks the
// MAX_SIZE upper bound first). Uses a direct shift offset within the matching
// zone instead of libgcc's __clzdi2.
[[nodiscard]] constexpr std::size_t class_of(std::size_t size) noexcept {
    if(size <= MIN_SIZE) {
        return 0;
    }
    for(const detail::size_zone& zone: detail::SIZE_ZONES) {
        if(size <= zone.max_size) {
            return zone.base_index + ((size - zone.base_size - 1) >> zone.step_shift);
        }
    }
    return CLASS_COUNT - 1;
}

// Smallest class index whose object size is >= `size` and a multiple of
// `align`. Caller guarantees `size <= MAX_SIZE`, `align <= MAX_SIZE`, and
// `align` is a power of two. Because every zone's bounds are multiples of its
// power-of-two step, rounding the request up to `align` before calling
// class_of() yields a class size divisible by `align`.
[[nodiscard]] constexpr std::size_t class_of(std::size_t size, std::size_t align) noexcept {
    const std::size_t req = size > 0 ? size : 1;
    const std::size_t aligned = (req + align - 1) & ~(align - 1);
    return class_of(aligned);
}

// Rounded allocation size: clamp `size` to [MIN_SIZE, MAX_SIZE] and round up to
// the covering size class.
[[nodiscard]] constexpr std::size_t allocation_size(std::size_t size) noexcept {
    return class_size(class_of(size));
}

static_assert(allocation_size(0) == MIN_SIZE);
static_assert(allocation_size(1) == MIN_SIZE);
static_assert(allocation_size(16) == 16);
static_assert(allocation_size(17) == 32, "a request between two classes rounds up");
static_assert(allocation_size(32) == 32);
static_assert(allocation_size(33) == 48);
static_assert(allocation_size(48) == 48);
static_assert(allocation_size(64) == 64);
static_assert(allocation_size(65) == 96);
static_assert(allocation_size(96) == 96);
static_assert(allocation_size(128) == 128);
static_assert(allocation_size(129) == 192);
static_assert(allocation_size(192) == 192);
static_assert(allocation_size(256) == 256);
static_assert(allocation_size(257) == 384);
static_assert(allocation_size(384) == 384);
static_assert(allocation_size(512) == 512);
static_assert(allocation_size(513) == 768);
static_assert(allocation_size(768) == 768);
static_assert(allocation_size(769) == 1024);
static_assert(allocation_size(1024) == 1024);
static_assert(class_of(0) == 0);
static_assert(class_of(1) == 0);
static_assert(class_of(16) == 0);
static_assert(class_of(17) == 1);
static_assert(class_of(32) == 1);
static_assert(class_of(33) == 2);
static_assert(class_of(48) == 2);
static_assert(class_of(64) == 3);
static_assert(class_of(65) == 4);
static_assert(class_of(96) == 4);
static_assert(class_of(128) == 5);
static_assert(class_of(129) == 6);
static_assert(class_of(192) == 6);
static_assert(class_of(256) == 7);
static_assert(class_of(257) == 8);
static_assert(class_of(384) == 8);
static_assert(class_of(512) == 9);
static_assert(class_of(513) == 10);
static_assert(class_of(768) == 10);
static_assert(class_of(769) == 11);
static_assert(class_of(1024) == 11);
static_assert(class_of(MAX_SIZE) == CLASS_COUNT - 1, "the classes must end at MAX_SIZE");
static_assert(MAX_SIZE == class_size(CLASS_COUNT - 1));
static_assert(class_of(0, 256) == class_of(256));
static_assert(class_of(80, 64) == class_of(128));
static_assert(class_of(260, 128) == class_of(384));
static_assert(class_of(641, 256) == class_of(768));
static_assert(DEFAULT_ALIGN == alignof(std::max_align_t),
              "a plain allocation must be aligned for every fundamental type");

// Allocate at least `size` bytes aligned to `align` by selecting the smallest
// class >= `size` whose object size is a multiple of `align`. Panics if
// `size > MAX_SIZE`, `align > MAX_SIZE`, or `align` is not a power of two;
// returns nullptr only on OOM (phymem exhausted or the class's 64 MiB arena
// full).
[[nodiscard]] void* alloc(std::size_t size, std::size_t align) noexcept;

[[nodiscard]] inline void* alloc(std::size_t size) noexcept {
    return alloc(size, DEFAULT_ALIGN);
}

// Return a block from alloc() to its class free list; free(nullptr) is a no-op.
// Panics (SEELE_ASSERT) if `pointer` is outside the heap window, misaligned for
// its class, or in an unmapped page. Double frees are not detected.
void free(void* pointer) noexcept;

// Aggregate allocation and arena-mapping counts across all size classes.
struct heap_stats {
    std::size_t live_objects = 0;
    std::size_t mapped_pages = 0;
};

// Capture live object count and mapped arena pages across all size classes.
// Acquires each class lock in turn (no cross-class lock nesting).
[[nodiscard]] heap_stats stats() noexcept;

}  // namespace heap
