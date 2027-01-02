#include "mm/heap.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "arch/riscv.h"
#include "concurrency/spinlock.h"
#include "diag/panic.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "util/lock_guard.h"

namespace {

// The heap and the address layout describe the same size classes from two
// sides: heap::class_size(index) is what one object of arena `index` occupies,
// so the two tables have to agree and the arithmetic below has to stay exact.
static_assert(heap::CLASS_COUNT == vm::k::HEAP_ARENA_COUNT,
              "the heap needs exactly one arena per size class");
static_assert(std::has_single_bit(vm::k::HEAP_ARENA_SIZE),
              "an arena must be a power of two, so the class is a slice of the address");
static_assert(std::has_single_bit(heap::MIN_SIZE) && heap::MIN_SIZE <= riscv::PGSIZE,
              "MIN_SIZE must be a power of two no larger than a page");
static_assert(heap::MAX_SIZE <= riscv::PGSIZE,
              "each mapped page must yield at least one object of the largest class");
static_assert(vm::k::HEAP_ARENA_SIZE >= heap::MAX_SIZE,
              "each arena must hold at least one object of the largest class");

// A free object holds the link to the next free object in its first bytes, so
// the free list needs no storage of its own -- the same trick phymem plays with
// free pages. The link lives under the heap address, which is readable and
// writable once mapped, and every object starts at a multiple of its class size
// from a page-aligned arena, so it is aligned enough for a pointer.
struct free_node {
    free_node* next;
};

static_assert(sizeof(free_node) <= heap::MIN_SIZE,
              "the smallest object must hold a free-list link");
static_assert(heap::MIN_SIZE % alignof(free_node) == 0,
              "every object must hold a link in alignment");

// One size class's mutable state. The arena itself is address space, not state,
// so it is named by vm::k::heap_arena(index) instead of being stored here.
struct freelist {
    // Unused objects of this class, or nullptr when there are none. They are
    // ordered by free time, not by address.
    free_node* free_list = nullptr;

    // How many bytes of this class's arena have been mapped, counted from the
    // arena's first page. Pages are mapped from the arena base upwards, so the
    // mapped part of the arena is exactly
    // [heap_arena(index), heap_arena(index) + mapped_bytes), and the next page to
    // map starts right at its end.
    uint64_t mapped_bytes = 0;

    // How many bytes from the arena base have been carved into whole objects.
    // Non-power-of-two class sizes do not divide PGSIZE evenly, so carving
    // contiguously across mapped pages eliminates page-tail waste and keeps
    // every object at an exact multiple of class_size(index) from the arena
    // base. [carved_bytes, mapped_bytes) is a partial tail waiting for the next
    // mapped page.
    uint64_t carved_bytes = 0;

    // Number of objects currently checked out of this size class.
    std::size_t live_objects = 0;

    // Serializes this class only. Allocating another class -- or another hart
    // allocating the same class -- is unaffected.
    Spinlock lock{};
};

// The free lists, indexed by class. "Nothing mapped, nothing free" is all zeroes,
// which is what static storage starts as, so the heap needs no init() call: the
// first allocation of a class maps its first page. `constinit` keeps this state
// free of dynamic initialization; the heap itself becomes usable once
// phymem::init() and vm::enable() have run.
constinit freelist g_lists[heap::CLASS_COUNT];

// Bytes from the start of the heap window to `address`. Only meaningful once
// in_heap_window() has accepted the address.
[[nodiscard]] constexpr uint64_t window_offset(Vaddr address) noexcept {
    return address - vm::k::HEAP_BASE;
}

[[nodiscard]] constexpr uint64_t window_size() noexcept {
    return vm::k::HEAP_ARENA_COUNT * vm::k::HEAP_ARENA_SIZE;
}

// True when `address` names a byte of the heap window. An address below
// HEAP_BASE wraps around to a huge offset, so this one comparison rejects both
// ends, and nothing outside the window (the direct map, the kernel image, a
// stack) is ever mistaken for heap.
[[nodiscard]] constexpr bool in_heap_window(Vaddr address) noexcept {
    return window_offset(address) < window_size();
}

// The class an address belongs to, read from its high bits: the window is cut
// into one arena per class, all the same size, so the offset divided by the
// arena size is the class index. The arena size is a power of two, so the
// division is a shift in the generated code -- and it is why free() needs
// neither a header nor a search.
[[nodiscard]] constexpr std::size_t class_of_address(Vaddr address) noexcept {
    return static_cast<std::size_t>(window_offset(address) / vm::k::HEAP_ARENA_SIZE);
}

// Give class `index` one more page: allocate a physical page, mmap it at the
// arena's next virtual page, and thread the page's objects onto the free list.
// Called with the class lock held, and only when that free list is empty.
//
// Returns false when there is nothing to grow into -- phymem is exhausted, or
// the arena (vm::k::HEAP_ARENA_SIZE, 64 MiB) is full -- and leaves everything
// unchanged.
[[nodiscard]] bool extend(freelist& list, std::size_t index) noexcept {
    // Running past the end of the arena means the class has used up its whole
    // HEAP_ARENA_SIZE (64 MiB); that is a "no memory" answer, like phymem
    // drying up, not a bug.
    if(list.mapped_bytes >= vm::k::HEAP_ARENA_SIZE) {
        return false;
    }

    phymem::UniquePage page = phymem::alloc();
    if(!page) {
        return false;
    }

    const Vaddr arena_base = vm::k::heap_arena(index);
    const Vaddr va = arena_base + list.mapped_bytes;
    vm::k::map(va, std::move(page));
    list.mapped_bytes += riscv::PGSIZE;

    // Carve whole objects contiguously from carved_bytes up to mapped_bytes so
    // non-power-of-two classes leave no unused tail at page boundaries and can
    // span into the newly mapped page. Pushing in increasing offset order
    // leaves the highest newly carved slot at the head of the free list.
    const uint64_t object_size = heap::class_size(index);
    while(list.carved_bytes + object_size <= list.mapped_bytes) {
        free_node* node = to_pointer<free_node>(arena_base + list.carved_bytes);
        node->next = list.free_list;
        list.free_list = node;
        list.carved_bytes += object_size;
    }
    return true;
}

}  // namespace

namespace heap {

void* alloc(std::size_t size, std::size_t align) noexcept {
    // The heap exists for small objects. A larger request has no class, and
    // rounding it up to MAX_SIZE would hand the caller a block smaller than asked
    // for, so it is a caller bug: page-sized buffers are phymem's job.
    SEELE_ASSERT(size <= MAX_SIZE, "heap: {} bytes is above the {} byte limit", size, MAX_SIZE);

    // The class ladder ends at MAX_SIZE and every object is aligned to its class
    // size, so an alignment above MAX_SIZE has no class that could satisfy it.
    // A non-power-of-two alignment could not be satisfied exactly either.
    SEELE_ASSERT(align != 0 && (align & (align - 1)) == 0,
                 "heap: alignment {} is not a power of two",
                 align);
    SEELE_ASSERT(align <= MAX_SIZE,
                 "heap: alignment {} is above the {} byte limit",
                 align,
                 MAX_SIZE);

    // Pick the smallest class covering `size` whose object size is a multiple
    // of `align`. Each arena starts on a 1 GiB boundary, so a slot at offset
    // `k * class_size` inherits every power-of-two factor dividing class_size.
    const std::size_t index = class_of(size, align);
    freelist& list = g_lists[index];

    LockGuard guard{list.lock};
    if(list.free_list == nullptr && !extend(list, index)) {
        return nullptr;
    }
    free_node* node = list.free_list;
    list.free_list = node->next;
    ++list.live_objects;
    return node;
}

void free(void* pointer) noexcept {
    // A delete-expression may pass a null pointer, and operator delete has to
    // accept one, so the no-op belongs here rather than at every call site.
    if(pointer == nullptr) {
        return;
    }

    // free() cannot report a bad pointer, and pushing one onto a free list would
    // overwrite whatever it points at -- the same reasoning phymem::free() uses.
    // Every check below therefore stops the kernel in every build.
    const Vaddr address = vaddr(pointer);
    SEELE_ASSERT(in_heap_window(address), "heap: free({}) is outside the heap window", address);

    // The class, and with it the object size and the free list, comes from the
    // address alone. This is the whole point of the window layout.
    const std::size_t index = class_of_address(address);
    const uint64_t object_size = class_size(index);
    freelist& list = g_lists[index];

    LockGuard guard{list.lock};

    // An aligned address inside the carved range always names an object slot,
    // and carved slots occupy [heap_arena(index), +carved_bytes): both checks
    // together reject an unmapped page, an uncarved page tail, an interior
    // pointer, and a pointer to another class. carved_bytes is read under the
    // lock because that is what extend() writes it under.
    const uint64_t arena_offset = address - vm::k::heap_arena(index);
    SEELE_ASSERT(arena_offset % object_size == 0,
                 "heap: free({}) is not a {}-byte object",
                 address,
                 object_size);
    SEELE_ASSERT(arena_offset < list.carved_bytes,
                 "heap: free({}) is outside the carved objects of this class",
                 address);

    free_node* node = reinterpret_cast<free_node*>(pointer);
    node->next = list.free_list;
    list.free_list = node;
    SEELE_ASSERT(list.live_objects > 0, "heap: free({}) underflowed class {}", address, index);
    --list.live_objects;
}

heap_stats stats() noexcept {
    heap_stats total{};
    for(freelist& list: g_lists) {
        LockGuard guard{list.lock};
        total.live_objects += list.live_objects;
        total.mapped_pages += static_cast<std::size_t>(list.mapped_bytes / riscv::PGSIZE);
    }
    return total;
}

}  // namespace heap
