#include "proc/fd_table.h"

#include <array>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <utility>
#include <variant>

#include "arch/riscv.h"
#include "diag/panic.h"
#include "fs/open_file.h"
#include "proc/process.h"
#include "uapi/syscall.h"
#include "util/lock_guard.h"
#include "util/unique_ptr.h"

namespace proc {

FdTable::FdTable() noexcept = default;

void ReservedFd::Deleter::operator() (uapi::Fd fd) const noexcept {
    if(table != nullptr) {
        (void)table->close(fd);
    }
}

ReservedFd::ReservedFd(FdTable& table, uapi::Fd fd) noexcept : m_slot(fd, Deleter{&table}) {}

uapi::Fd ReservedFd::insert(FdObject&& object) noexcept {
    SEELE_ASSERT(static_cast<bool>(m_slot), "proc: ReservedFd::insert() on empty reservation");
    FdTable* const table = m_slot.get_deleter().table;
    SEELE_ASSERT(table != nullptr, "proc: ReservedFd::insert() without owning FdTable");

    const uapi::Fd fd = m_slot.get();
    const bool inserted = table->insert_at(fd, std::move(object));
    SEELE_ASSERT(inserted, "proc: ReservedFd::insert() into invalid fd {}", fd);
    (void)m_slot.release();
    return fd;
}

FdTable::~FdTable() noexcept {
    if(m_count > 0) {
        SEELE_ASSERT(
            Spinlock::held_depth() == 0 && riscv::is_intr_on(),
            "proc: destroying non-empty FdTable with {} live fd(s) in non-sleepable " "context",
            m_count);
        clear();
    }
}

std::optional<uapi::Fd> FdTable::insert(FdObject&& object) noexcept {
    SEELE_ASSERT(!std::holds_alternative<std::monostate>(object),
                 "proc: FdTable::insert() with empty FdObject");

    LockGuard guard{m_lock};
    for(size_t i = 0; i < MAX_FDS; ++i) {
        if(std::holds_alternative<std::monostate>(m_slots[i])) {
            m_slots[i] = std::move(object);
            ++m_count;
            return static_cast<uapi::Fd>(i);
        }
    }
    return std::nullopt;
}

bool FdTable::insert_at(uapi::Fd fd, FdObject&& object) noexcept {
    SEELE_ASSERT(!std::holds_alternative<std::monostate>(object),
                 "proc: FdTable::insert_at() with empty FdObject");
    if(!is_valid_fd(fd)) {
        return false;
    }

    const size_t idx = static_cast<size_t>(fd);
    FdObject displaced{};
    {
        LockGuard guard{m_lock};
        if(std::holds_alternative<std::monostate>(m_slots[idx])) {
            ++m_count;
        } else {
            std::swap(displaced, m_slots[idx]);
        }
        m_slots[idx] = std::move(object);
    }
    return true;
}

std::optional<ReservedFd> FdTable::reserve() noexcept {
    LockGuard guard{m_lock};
    for(size_t i = 0; i < MAX_FDS; ++i) {
        if(std::holds_alternative<std::monostate>(m_slots[i])) {
            m_slots[i] = FdReservation{};
            ++m_count;
            return ReservedFd{*this, static_cast<uapi::Fd>(i)};
        }
    }
    return std::nullopt;
}

std::optional<FdObject> FdTable::get_any(uapi::Fd fd) const noexcept {
    if(!is_valid_fd(fd)) {
        return std::nullopt;
    }

    const size_t idx = static_cast<size_t>(fd);
    LockGuard guard{m_lock};
    if(std::holds_alternative<std::monostate>(m_slots[idx])) {
        return std::nullopt;
    }
    return m_slots[idx];
}

Result<uapi::Fd> FdTable::dup(uapi::Fd oldfd) noexcept {
    if(!is_valid_fd(oldfd)) {
        return std::unexpected(uapi::err::BADF);
    }

    const size_t old_idx = static_cast<size_t>(oldfd);
    LockGuard guard{m_lock};
    if(std::holds_alternative<std::monostate>(m_slots[old_idx]) ||
       std::holds_alternative<FdReservation>(m_slots[old_idx])) {
        return std::unexpected(uapi::err::BADF);
    }

    for(size_t i = 0; i < MAX_FDS; ++i) {
        if(std::holds_alternative<std::monostate>(m_slots[i])) {
            m_slots[i] = m_slots[old_idx];
            ++m_count;
            return static_cast<uapi::Fd>(i);
        }
    }
    return std::unexpected(uapi::err::MFILE);
}

Result<uapi::Fd> FdTable::dup2(uapi::Fd oldfd, uapi::Fd newfd) noexcept {
    if(!is_valid_fd(oldfd) || !is_valid_fd(newfd)) {
        return std::unexpected(uapi::err::BADF);
    }

    const size_t old_idx = static_cast<size_t>(oldfd);
    const size_t new_idx = static_cast<size_t>(newfd);

    FdObject displaced{};
    {
        LockGuard guard{m_lock};
        if(std::holds_alternative<std::monostate>(m_slots[old_idx]) ||
           std::holds_alternative<FdReservation>(m_slots[old_idx])) {
            return std::unexpected(uapi::err::BADF);
        }
        if(old_idx == new_idx) {
            return newfd;
        }
        if(std::holds_alternative<FdReservation>(m_slots[new_idx])) {
            return std::unexpected(uapi::err::BADF);
        }
        if(std::holds_alternative<std::monostate>(m_slots[new_idx])) {
            ++m_count;
        } else {
            std::swap(displaced, m_slots[new_idx]);
        }
        m_slots[new_idx] = m_slots[old_idx];
    }
    return newfd;
}

Result<UniquePtr<FdTable>>
    FdTable::clone(std::span<const uapi::spawn_fd_map> fd_map) const noexcept {
    static_assert(MAX_FDS >= 3);

    if(fd_map.size() > MAX_FD_MAP) {
        return std::unexpected(uapi::err::INVAL);
    }
    for(const uapi::spawn_fd_map& entry: fd_map) {
        if(!is_valid_fd(entry.child_fd)) {
            return std::unexpected(uapi::err::BADF);
        }
        if(entry.parent_fd != uapi::INVALID_FD && !is_valid_fd(entry.parent_fd)) {
            return std::unexpected(uapi::err::BADF);
        }
    }

    // Declared outside `m_lock` so any error path drops retained references
    // strictly after releasing the leaf spinlock.
    std::array<std::optional<FdObject>, 3> default_fds{};
    std::array<std::optional<FdObject>, MAX_FD_MAP> mapped_objs{};
    bool bad_parent = false;
    {
        LockGuard guard{m_lock};
        for(size_t fd = 0; fd < default_fds.size(); ++fd) {
            if(!std::holds_alternative<std::monostate>(m_slots[fd]) &&
               !std::holds_alternative<FdReservation>(m_slots[fd])) {
                default_fds[fd] = m_slots[fd];
            }
        }
        for(size_t i = 0; i < fd_map.size(); ++i) {
            const uapi::spawn_fd_map& entry = fd_map[i];
            if(entry.parent_fd == uapi::INVALID_FD) {
                continue;
            }
            const size_t parent_idx = static_cast<size_t>(entry.parent_fd);
            if(std::holds_alternative<std::monostate>(m_slots[parent_idx]) ||
               std::holds_alternative<FdReservation>(m_slots[parent_idx])) {
                bad_parent = true;
                break;
            }
            mapped_objs[i] = m_slots[parent_idx];
        }
    }
    if(bad_parent) {
        return std::unexpected(uapi::err::BADF);
    }

    // Allocate and populate the child table after releasing `this->m_lock` so
    // two `FdTable` leaf locks are never nested.
    UniquePtr<FdTable> dst = make_unique<FdTable>();
    for(uapi::Fd fd = 0; fd < 3; ++fd) {
        auto& obj = default_fds[static_cast<size_t>(fd)];
        if(obj.has_value()) {
            SEELE_ASSERT(dst->insert_at(fd, std::move(*obj)),
                         "proc: default fd {} out of range",
                         fd);
        }
    }
    for(size_t i = 0; i < fd_map.size(); ++i) {
        const uapi::spawn_fd_map& entry = fd_map[i];
        if(entry.parent_fd == uapi::INVALID_FD) {
            (void)dst->close(entry.child_fd);
        } else {
            SEELE_ASSERT(dst->insert_at(entry.child_fd, std::move(*mapped_objs[i])),
                         "proc: mapped fd {} out of range",
                         entry.child_fd);
        }
    }
    return dst;
}

bool FdTable::close(uapi::Fd fd) noexcept {
    if(!is_valid_fd(fd)) {
        return false;
    }
    const size_t idx = static_cast<size_t>(fd);

    FdObject removed{};
    {
        LockGuard guard{m_lock};
        if(std::holds_alternative<std::monostate>(m_slots[idx])) {
            return false;
        }
        std::swap(removed, m_slots[idx]);
        --m_count;
    }
    return true;
}

void FdTable::clear() noexcept {
    for(size_t i = 0; i < MAX_FDS; ++i) {
        FdObject removed{};
        {
            LockGuard guard{m_lock};
            if(std::holds_alternative<std::monostate>(m_slots[i])) {
                continue;
            }
            std::swap(removed, m_slots[i]);
            --m_count;
        }
    }
}

size_t FdTable::count() const noexcept {
    LockGuard guard{m_lock};
    return m_count;
}

}  // namespace proc
