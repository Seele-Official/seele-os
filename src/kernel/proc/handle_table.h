#pragma once

// Per-process abstract kernel object handle table (`HandleTable`).
//
// Maps user-visible integer handles (`HANDLE_BASE..HANDLE_BASE+MAX_HANDLES-1`)
// to reference-counted kernel objects (`HandleObject`). `0..2` stay reserved
// for `STDIN_FD`/`STDOUT_FD`/`STDERR_FD` so future stream/file objects can
// share the same handle number space without colliding with process handles.
//
// Locking & lifetime invariants:
// - `m_lock` is a strict leaf spinlock: no other lock is acquired while holding
//   `m_lock`, and no `RefPtr::release()` ever runs under `m_lock`.
// - `close()` and `clear()` swap slots into a local `HandleObject` under
//   `m_lock` and let the reference drop only after releasing `m_lock`.
// - `Process` clears its `HandleTable` immediately upon reaching
//   `ProcessState::Exited` (and again in `on_zero_refs()`), breaking any
//   cross-process or self-referential handle cycles.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <variant>

#include "concurrency/lock_guard.h"
#include "concurrency/spinlock.h"
#include "uapi/syscall.h"
#include "util/ref_ptr.h"

namespace proc {

class Process;

using ProcessHandle = RefPtr<Process>;
using Handle = uint64_t;

inline constexpr Handle HANDLE_BASE = uapi::HANDLE_BASE;
inline constexpr size_t MAX_HANDLES = 32;

// Extensible sum type for handle-managed kernel objects.
using HandleObject = std::variant<std::monostate, ProcessHandle>;

class HandleTable {
public:
    HandleTable() noexcept;
    ~HandleTable() noexcept;

    HandleTable(const HandleTable&) = delete;
    HandleTable& operator= (const HandleTable&) = delete;
    HandleTable(HandleTable&&) = delete;
    HandleTable& operator= (HandleTable&&) = delete;

    // Insert a non-empty `object` into the lowest free slot and return its
    // handle ID, or `std::nullopt` if all `MAX_HANDLES` slots are occupied
    // (leaving `object` untouched so the caller drops it outside the lock).
    [[nodiscard]] std::optional<Handle> insert(HandleObject&& object) noexcept;

    // Look up `handle` and retain a copy if the slot holds type `T`. Returns an
    // empty `T` if `handle` is out of range, closed, or holds a different type.
    template <typename T>
    [[nodiscard]] T get(Handle handle) const noexcept {
        if(handle < HANDLE_BASE) {
            return {};
        }
        const size_t idx = static_cast<size_t>(handle - HANDLE_BASE);
        if(idx >= MAX_HANDLES) {
            return {};
        }
        LockGuard guard{m_lock};
        if(const auto* ptr = std::get_if<T>(&m_slots[idx]); ptr != nullptr) {
            return *ptr;
        }
        return {};
    }

    // Close `handle` and drop its kernel object reference outside `m_lock`.
    // Returns false if `handle` is out of range or already empty.
    [[nodiscard]] bool close(Handle handle) noexcept;

    // Release all open handles (dropping references outside `m_lock`). Safe to
    // call repeatedly.
    void clear() noexcept;

    // Number of currently occupied handle slots.
    [[nodiscard]] size_t count() const noexcept;

private:
    mutable Spinlock m_lock{};
    std::array<HandleObject, MAX_HANDLES> m_slots{};
    size_t m_count = 0;
};

}  // namespace proc
