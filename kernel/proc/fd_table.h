#pragma once

// Per-process unified 0-based file descriptor table (`FdTable`).
//
// Maps user-visible 0-based integer descriptors (`0..MAX_FDS-1`) to
// reference-counted kernel objects (`FdObject`: `RefPtr<Process>` or
// `RefPtr<fs::OpenFile>`), or temporarily to an `FdReservation` placeholder
// while a descriptor is being published.
//
// Locking & lifetime invariants:
// - `m_lock` is a strict leaf spinlock: no other lock is acquired while holding
//   `m_lock`, and no `RefPtr::release()` ever runs under `m_lock`.
// - `insert_at()`, `dup2()`, `close()`, and `clear()` swap displaced/removed
//   slots into a local `FdObject` under `m_lock` and let the reference drop
//   only after releasing `m_lock`.
// - `reserve()` occupies a free slot with an `FdReservation` placeholder and
//   returns an RAII `ReservedFd`; `ReservedFd::insert()` fills the placeholder
//   and disarms automatic `close()`.
// - `Process` clears its `FdTable` in interrupts-enabled context when the
//   last active thread retires (or on 0-thread `terminate()`), and
//   `on_zero_refs()` clears it for a never-started `Created` process, breaking
//   any cross-process or self-referential cycles.
// - `~FdTable()` safely calls `clear()` when non-empty in interrupts-enabled,
//   lock-free context (supporting RAII cleanup of pre-built tables on error
//   paths) and asserts against non-sleepable destruction; `Process::on_zero_refs()`
//   additionally asserts `m_fds->count() == 0` so exited-process reclamation
//   with `SIE == 0` never drops descriptors.

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <variant>

#include "concurrency/spinlock.h"
#include "mm/heap.h"
#include "uapi/syscall.h"
#include "util/lock_guard.h"
#include "util/ref_ptr.h"
#include "util/result.h"
#include "util/unique_ptr.h"
#include "util/unique_resource.h"

namespace fs {
class OpenFile;
}  // namespace fs

namespace proc {

class Process;

inline constexpr uapi::Fd INVALID_FD = uapi::INVALID_FD;
inline constexpr size_t MAX_FDS = 32;
inline constexpr size_t MAX_FD_MAP = 64;

// Extensible sum type for fd-managed kernel objects; `FdReservation` marks a
// slot reserved for a pending insertion.
struct FdReservation {};

using FdObject = std::variant<std::monostate, FdReservation, RefPtr<Process>, RefPtr<fs::OpenFile>>;

class FdTable;

// RAII owner for a descriptor slot reserved by `FdTable::reserve()`. An
// unfilled reservation is released with `FdTable::close()` on destruction;
// `insert()` installs an object into the reserved slot and disarms cleanup.
class ReservedFd {
public:
    ReservedFd() noexcept : m_slot(INVALID_FD, Deleter{}) {}

    ReservedFd(const ReservedFd&) = delete;
    ReservedFd& operator= (const ReservedFd&) = delete;
    ReservedFd(ReservedFd&&) noexcept = default;
    ReservedFd& operator= (ReservedFd&&) noexcept = default;

    [[nodiscard]] uapi::Fd fd() const noexcept {
        return m_slot.get();
    }

    // Install `object` into the reserved slot, disarm automatic release, and
    // return the installed descriptor. The reserved fd is valid, so
    // insertion cannot fail.
    [[nodiscard]] uapi::Fd insert(FdObject&& object) noexcept;

private:
    friend class FdTable;

    struct Deleter {
        FdTable* table = nullptr;
        void operator() (uapi::Fd fd) const noexcept;
    };

    ReservedFd(FdTable& table, uapi::Fd fd) noexcept;
    UniqueResource<uapi::Fd, Deleter, INVALID_FD> m_slot;
};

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

    // Reserve the lowest free descriptor slot (`0..MAX_FDS-1`) by installing
    // an `FdReservation` placeholder and return an RAII handle, or
    // `std::nullopt` if all slots are occupied. The caller installs an object
    // at that slot with `ReservedFd::insert()`; destroying the handle without
    // installing an object cancels the reservation.
    [[nodiscard]] std::optional<ReservedFd> reserve() noexcept;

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
    // reserved, or `MFILE` if the table is full.
    [[nodiscard]] Result<uapi::Fd> dup(uapi::Fd oldfd) noexcept;

    // Duplicate `oldfd` onto `newfd` (generic over any `FdObject`
    // alternative). Returns `BADF` if either descriptor is out of range or
    // `oldfd` is empty or reserved, or if `newfd` is reserved. If
    // `oldfd == newfd`, succeeds as a no-op; otherwise drops any displaced
    // object at `newfd` outside `m_lock`.
    [[nodiscard]] Result<uapi::Fd> dup2(uapi::Fd oldfd, uapi::Fd newfd) noexcept;

    // Snapshot open default fds (`0/1/2`) and every `parent_fd` referenced by
    // `fd_map` atomically under a single `m_lock` pass, then construct a new
    // `FdTable` with those entries and `fd_map` overrides/closes applied.
    // Returns `INVAL` if `fd_map.size() > MAX_FD_MAP`, or `BADF` if any
    // `child_fd`/`parent_fd` is out of range or a referenced `parent_fd` is
    // closed or reserved. Reserved slots are never inherited.
    [[nodiscard]] Result<UniquePtr<FdTable>>
        clone(std::span<const uapi::spawn_fd_map> fd_map = {}) const noexcept;

    // Close `fd` and drop its kernel object reference outside `m_lock`.
    // Returns false if `fd` is out of range or already empty. Closing a
    // reserved slot cancels the reservation.
    [[nodiscard]] bool close(uapi::Fd fd) noexcept;

    // Release all open fds and clear any pending reservations (dropping
    // references outside `m_lock`). Safe to call repeatedly.
    void clear() noexcept;

    // Number of currently occupied fd slots, including reservations.
    [[nodiscard]] size_t count() const noexcept;

private:
    mutable Spinlock m_lock{};
    std::array<FdObject, MAX_FDS> m_slots{};
    size_t m_count = 0;
};

static_assert(sizeof(FdTable) <= heap::MAX_SIZE,
              "proc::FdTable must fit in one kernel heap size class");

}  // namespace proc
