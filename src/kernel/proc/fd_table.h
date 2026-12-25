#pragma once

// Per-process unified 0-based file descriptor table (`FdTable`).
//
// Maps user-visible 0-based integer descriptors (`0..MAX_FDS-1`) to
// reference-counted kernel objects (`FdObject`: `RefPtr<Process>` or
// `RefPtr<fs::OpenFile>`).
//
// Locking & lifetime invariants:
// - `m_lock` is a strict leaf spinlock: no other lock is acquired while holding
//   `m_lock`, and no `RefPtr::release()` ever runs under `m_lock`.
// - `insert_at()`, `dup2()`, `close()`, and `clear()` swap displaced/removed
//   slots into a local `FdObject` under `m_lock` and let the reference drop
//   only after releasing `m_lock`.
// - `Process` clears its `FdTable` in interrupts-enabled context when the
//   last active thread retires (or on 0-thread `terminate()`), and again in
//   `on_zero_refs()`, breaking any cross-process or self-referential cycles.

#include <array>
#include <cstddef>
#include <optional>
#include <variant>

#include "concurrency/lock_guard.h"
#include "concurrency/spinlock.h"
#include "mm/heap.h"
#include "uapi/syscall.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace fs {
class OpenFile;
}  // namespace fs

namespace proc {

class Process;

inline constexpr uapi::Fd INVALID_FD = uapi::INVALID_FD;
inline constexpr size_t MAX_FDS = 32;

// Extensible sum type for fd-managed kernel objects.
using FdObject = std::variant<std::monostate, RefPtr<Process>, RefPtr<fs::OpenFile>>;

class FdTable {
public:
    FdTable() noexcept;
    ~FdTable() noexcept;

    FdTable(const FdTable&) = delete;
    FdTable& operator= (const FdTable&) = delete;
    FdTable(FdTable&&) = delete;
    FdTable& operator= (FdTable&&) = delete;

    [[nodiscard]] static constexpr bool is_valid_fd(uapi::Fd fd) noexcept {
        return fd >= 0 && static_cast<size_t>(fd) < MAX_FDS;
    }

    // Insert a non-empty `object` into the lowest free slot (`0..MAX_FDS-1`)
    // and return its descriptor, or `std::nullopt` if all `MAX_FDS` slots
    // are occupied (leaving `object` untouched so the caller drops it outside
    // the lock).
    [[nodiscard]] std::optional<uapi::Fd> insert(FdObject&& object) noexcept;

    // Insert a non-empty `object` at `fd`, replacing any previously occupied
    // entry (which is swapped out and dropped outside `m_lock`). Returns false
    // without consuming `object` if `!is_valid_fd(fd)`.
    [[nodiscard]] bool insert_at(uapi::Fd fd, FdObject&& object) noexcept;

    // Look up `fd` and retain a copy if the slot holds type `T`. Returns an
    // empty `T` if `fd` is out of range, closed, or holds a different type.
    template <typename T>
    [[nodiscard]] T get(uapi::Fd fd) const noexcept {
        if(!is_valid_fd(fd)) {
            return {};
        }
        const size_t idx = static_cast<size_t>(fd);
        LockGuard guard{m_lock};
        if(const auto* ptr = std::get_if<T>(&m_slots[idx]); ptr != nullptr) {
            return *ptr;
        }
        return {};
    }

    // Look up `fd` and return a retained `FdObject` copy if occupied, or
    // `std::nullopt` if `fd` is out of range or closed.
    [[nodiscard]] std::optional<FdObject> get_any(uapi::Fd fd) const noexcept;

    // Duplicate `oldfd` into the lowest free descriptor slot (generic over any
    // `FdObject` alternative). Returns `BADF` if `oldfd` is invalid/empty,
    // or `MFILE` if the table is full.
    [[nodiscard]] Result<uapi::Fd> dup(uapi::Fd oldfd) noexcept;

    // Duplicate `oldfd` onto `newfd` (generic over any `FdObject`
    // alternative). Returns `BADF` if either descriptor is out of range or
    // `oldfd` is empty. If `oldfd == newfd`, succeeds as a no-op; otherwise
    // drops any displaced object at `newfd` outside `m_lock`.
    [[nodiscard]] Result<uapi::Fd> dup2(uapi::Fd oldfd, uapi::Fd newfd) noexcept;

    // Close `fd` and drop its kernel object reference outside `m_lock`.
    // Returns false if `fd` is out of range or already empty.
    [[nodiscard]] bool close(uapi::Fd fd) noexcept;

    // Release all open fds (dropping references outside `m_lock`). Safe to
    // call repeatedly.
    void clear() noexcept;

    // Number of currently occupied fd slots.
    [[nodiscard]] size_t count() const noexcept;

private:
    mutable Spinlock m_lock{};
    std::array<FdObject, MAX_FDS> m_slots{};
    size_t m_count = 0;
};

static_assert(sizeof(FdTable) <= heap::MAX_SIZE,
              "proc::FdTable must fit in one kernel heap size class");

}  // namespace proc
