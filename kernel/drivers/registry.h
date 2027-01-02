#pragma once

// The driver core: match devices against drivers, probe in level order, and
// hand each driver a private state block.
//
// A descriptor is plain constant data (a name, a compatibility list, a level,
// a priority and a function pointer), so the registry is a compile-time table
// in drivers/table.cc. The core only sees it
// through registered(), so it never references a concrete driver; adding a
// driver does not touch this file.

#include <cstddef>
#include <cstdint>
#include <span>

#include "platform/device.h"
#include "util/interface.h"

namespace drivers {

// Probe order. Levels are a hard boundary: a lower level runs to completion
// before the next one starts. Core is for the allocator and interrupt
// controller; Device for ordinary peripherals; Late for drivers that need
// interrupts or a work queue.
//
// There is deliberately no Early level. Pre-paging output and power fallbacks
// are platform-shaped and live in platform/early.h: they cannot depend on
// device enumeration, the private-state arena, or the console lock.
enum class InitLevel : uint8_t {
    Core,
    Device,
    Late,
};

// Alignment guaranteed by the private-state arena. Drivers that construct
// their object there should assert that its alignment fits this contract.
constexpr size_t PRIVATE_STATE_ALIGN = 16;

// `priv` is the driver's zero-initialised state block (or nullptr when
// priv_size is zero), aligned to 16 bytes -- the fundamental alignment. A
// driver whose state is over-aligned must allocate that storage itself and
// keep only a pointer here. Dispatchers that inspect hardware before deciding
// a concrete object type may set `priv_size = 0` and call `alloc_private<T>()`
// during probe(). Returning `Absent` marks an empty or unsupported slot without
// treating it as a probe error; both `Absent` and `Failed` roll back any arena
// storage taken during that probe call. Bound objects and their interfaces must
// live for the rest of the kernel; the core discovers and attaches them.
enum class ProbeStatus : uint8_t {
    Bound,
    Absent,
    Failed,
};

struct probe_result {
    ProbeStatus status = ProbeStatus::Failed;
    Queryable* object = nullptr;

    [[nodiscard]] static constexpr probe_result bound(Queryable* obj) noexcept {
        return obj != nullptr ? probe_result{ProbeStatus::Bound, obj} : failed();
    }

    [[nodiscard]] static constexpr probe_result absent() noexcept {
        return probe_result{ProbeStatus::Absent, nullptr};
    }

    [[nodiscard]] static constexpr probe_result failed() noexcept {
        return probe_result{ProbeStatus::Failed, nullptr};
    }
};

using Probe = probe_result (*)(platform::Device& device, void* priv) noexcept;

// Allocate a zero-initialised block from the driver private-state arena during
// probe(). `align` must be a power of two. Returns nullptr when the arena is
// exhausted. Allocations made during a probe that returns `Absent` or `Failed`
// are automatically rolled back.
[[nodiscard]] void* alloc_private(size_t size, size_t align = PRIVATE_STATE_ALIGN) noexcept;

template <typename T>
[[nodiscard]] void* alloc_private() noexcept {
    return alloc_private(sizeof(T), alignof(T));
}

struct descriptor {
    const char* name;
    const char* const* match;  // nullptr-terminated list of compatible strings
    InitLevel level;
    int priority;        // larger wins, so a specific driver can outrank a generic one
    uint32_t priv_size;  // 0 means no private state; the core passes nullptr
    Probe probe;
};

// Every driver in the image, in registration order. Implemented by
// drivers/table.cc; the driver core only iterates it.
[[nodiscard]] std::span<const descriptor* const> registered() noexcept;

// The descriptor that should drive `device`: the match with the highest
// priority, earliest registration first on a tie. nullptr when nothing matches.
[[nodiscard]] const descriptor* match(const platform::Device& device) noexcept;

// Probe every unbound device whose best match belongs to `level`, in
// (priority descending, registration order) order. Each device is probed once.
void probe(InitLevel level, std::span<platform::Device> devices) noexcept;

// probe() at each level in order: Core, Device, Late.
void probe_all(std::span<platform::Device> devices) noexcept;

}  // namespace drivers
