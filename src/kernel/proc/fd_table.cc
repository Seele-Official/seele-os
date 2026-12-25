#include "proc/fd_table.h"

#include <cstddef>
#include <expected>
#include <optional>
#include <utility>
#include <variant>

#include "concurrency/lock_guard.h"
#include "diag/panic.h"
#include "fs/open_file.h"
#include "proc/process.h"

namespace proc {

FdTable::FdTable() noexcept = default;

FdTable::~FdTable() noexcept {
    SEELE_ASSERT(m_count == 0, "proc: destroying FdTable with {} live fd(s)", m_count);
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
    if(std::holds_alternative<std::monostate>(m_slots[old_idx])) {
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
        if(std::holds_alternative<std::monostate>(m_slots[old_idx])) {
            return std::unexpected(uapi::err::BADF);
        }
        if(old_idx == new_idx) {
            return newfd;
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
