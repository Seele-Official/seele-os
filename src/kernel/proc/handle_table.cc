#include "proc/handle_table.h"

#include <cstddef>
#include <optional>
#include <utility>
#include <variant>

#include "concurrency/lock_guard.h"
#include "diag/panic.h"
#include "proc/process.h"

namespace proc {

HandleTable::HandleTable() noexcept = default;

HandleTable::~HandleTable() noexcept {
    SEELE_ASSERT(m_count == 0, "proc: destroying HandleTable with {} live handle(s)", m_count);
}

std::optional<Handle> HandleTable::insert(HandleObject&& object) noexcept {
    SEELE_ASSERT(!std::holds_alternative<std::monostate>(object),
                 "proc: HandleTable::insert() with empty HandleObject");

    LockGuard guard{m_lock};
    for(size_t i = 0; i < MAX_HANDLES; ++i) {
        if(std::holds_alternative<std::monostate>(m_slots[i])) {
            m_slots[i] = std::move(object);
            ++m_count;
            return HANDLE_BASE + i;
        }
    }
    return std::nullopt;
}

bool HandleTable::close(Handle handle) noexcept {
    if(handle < HANDLE_BASE) {
        return false;
    }
    const size_t idx = static_cast<size_t>(handle - HANDLE_BASE);
    if(idx >= MAX_HANDLES) {
        return false;
    }

    HandleObject removed{};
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

void HandleTable::clear() noexcept {
    for(size_t i = 0; i < MAX_HANDLES; ++i) {
        HandleObject removed{};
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

size_t HandleTable::count() const noexcept {
    LockGuard guard{m_lock};
    return m_count;
}

}  // namespace proc
