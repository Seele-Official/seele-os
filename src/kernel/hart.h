#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "panic.h"

// Maximum number of harts the kernel can describe.
//
// A build parameter, not a source constant: CMake passes it as -DSEELE_MAX_HARTS
// (see CMakeLists.txt, "Kernel build parameters") and the guard below makes a
// build that forgets it fail here rather than quietly picking a different
// hart count than the one on the configure command line.
//
// The single hart bound in the kernel. One number sizes platform::Info's FDT
// hart list (platform/platform.h), every subsystem's PerHart<T> array, and
// the boot stack pool (boot/stack.h), so none of those bounds can drift apart:
// every hart gets a dense cpuid, and PerHart<T> is indexed by exactly that
// cpuid. start.cc static_asserts the pool equality. Kernel stacks live in the
// shared root-508 arena (one slot per thread, see mm/vm.h), so MAX_HARTS does
// not bound a stack window.
#ifndef SEELE_MAX_HARTS
#error "SEELE_MAX_HARTS is not defined: build the kernel through CMake (see CMakeLists.txt)"
#endif

inline constexpr std::size_t MAX_HARTS = SEELE_MAX_HARTS;
inline constexpr std::size_t CACHE_LINE_SIZE = 64;

// The current hart's dense index, 0..MAX_HARTS-1.
//
// _entry (start.S) assigns it before any C++ code runs: hart 0 is the boot hart
// and keeps 0, every other hart takes the next value from an atomic
// arrival-order counter. The hardware hartid is not this index -- firmware is
// allowed to hand out sparse or large hartids -- so a hart that needs the
// hardware id records it via hart::init() in kmain(). cpuid() is what indexes
// PerHart<T> and what spinlocks store as their owner.
[[nodiscard]] uint64_t cpuid() noexcept;

namespace hart {

// Record this hart's firmware hartid during boot (before enabling interrupts).
void init(uint64_t hardware_hartid) noexcept;

// Return this hart's firmware hartid recorded by `hart::init()`.
[[nodiscard]] uint64_t hartid() noexcept;

}  // namespace hart

// Cache-line-isolated per-hart static storage indexed by dense `cpuid()`.
//
// Each subsystem owns its per-hart state privately as `static constinit
// PerHart<State>` rather than sharing a kernel-wide `cpu` struct. Slots are
// aligned to `CACHE_LINE_SIZE` to prevent false sharing across harts, and `T`
// must be trivially destructible so static instances never emit `__cxa_atexit`
// calls in freestanding builds.
template <typename T>
class PerHart {
    static_assert(std::is_trivially_destructible_v<T>,
                  "PerHart<T> requires a trivially destructible type");

    struct alignas(CACHE_LINE_SIZE) slot {
        T value{};
    };

public:
    constexpr PerHart() noexcept = default;
    ~PerHart() noexcept = default;

    PerHart(const PerHart&) = delete;
    PerHart& operator= (const PerHart&) = delete;
    PerHart(PerHart&&) = delete;
    PerHart& operator= (PerHart&&) = delete;

    // Return the current hart's slot. Lockless and assert-free so panic and
    // stacktrace paths can read per-hart state safely without recursion.
    [[nodiscard]] T& local() noexcept {
        return m_slots[cpuid()].value;
    }

    [[nodiscard]] const T& local() const noexcept {
        return m_slots[cpuid()].value;
    }

    // Return the slot for dense `cpu_id` (used for cross-hart operations).
    [[nodiscard]] T& at(uint64_t cpu_id) noexcept {
        SEELE_ASSERT(cpu_id < MAX_HARTS, "PerHart::at(): cpuid {} out of range", cpu_id);
        return m_slots[cpu_id].value;
    }

    [[nodiscard]] const T& at(uint64_t cpu_id) const noexcept {
        SEELE_ASSERT(cpu_id < MAX_HARTS, "PerHart::at(): cpuid {} out of range", cpu_id);
        return m_slots[cpu_id].value;
    }

private:
    slot m_slots[MAX_HARTS]{};
};
