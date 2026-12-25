#pragma once

// Common syscall boundary helpers for reading/writing user-space structs and
// paths without directly dereferencing user pointers (`sstatus.SUM == 0`).

#include <cstddef>
#include <expected>
#include <string_view>
#include <type_traits>
#include <string.h>

#include "arch/riscv.h"
#include "diag/panic.h"
#include "fs/types.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "proc/fd_table.h"
#include "proc/process.h"
#include "proc/thread.h"
#include "sched/schedule.h"
#include "uapi/syscall.h"
#include "util/result.h"

namespace syscall {

[[nodiscard]] inline proc::Thread* current_thread() noexcept {
    proc::Thread* const current = sched::current();
    SEELE_ASSERT(current != nullptr, "syscall: no current thread");
    return current;
}

[[nodiscard]] inline proc::Process& current_process() noexcept {
    return current_thread()->process();
}

[[nodiscard]] inline Paddr current_pagetable() noexcept {
    return current_process().pagetable();
}

template <typename T>
[[nodiscard]] constexpr Vaddr user_vaddr(uapi::UserPtr<T> ptr) noexcept {
    return vaddr(ptr.raw());
}

[[nodiscard]] constexpr bool is_valid_fd(uapi::Fd fd) noexcept {
    return proc::FdTable::is_valid_fd(fd);
}

template <typename T>
[[nodiscard]] inline Result<T> copy_user_struct(Paddr pt, uapi::UserPtr<const T> ptr) noexcept {
    static_assert(std::is_trivially_copyable_v<T>,
                  "copy_user_struct requires a trivially copyable wire type");
    if(!ptr) {
        return std::unexpected(uapi::err::FAULT);
    }
    T out{};
    if(!vm::copy_from_user(pt, &out, user_vaddr(ptr), sizeof(T))) {
        return std::unexpected(uapi::err::FAULT);
    }
    return out;
}

template <typename T>
    requires (!std::is_const_v<T>)
[[nodiscard]] inline Result<T> copy_user_struct(Paddr pt, uapi::UserPtr<T> ptr) noexcept {
    return copy_user_struct<T>(pt, uapi::UserPtr<const T>{ptr.raw()});
}

template <typename T>
[[nodiscard]] inline Result<void> copy_to_user_struct(Paddr pt,
                                                      uapi::UserPtr<T> ptr,
                                                      const T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>,
                  "copy_to_user_struct requires a trivially copyable wire type");
    if(!ptr) {
        return std::unexpected(uapi::err::FAULT);
    }
    const Vaddr dst_va = user_vaddr(ptr);
    if(!vm::u::is_mapped(pt, dst_va, sizeof(T), riscv::PTE_R | riscv::PTE_W)) {
        return std::unexpected(uapi::err::FAULT);
    }
    if(!vm::copy_to_user(pt, dst_va, &value, sizeof(T))) {
        return std::unexpected(uapi::err::FAULT);
    }
    return {};
}

// Copy a user path slice `[path, path + len)` into `out`, rejecting empty
// paths (`INVAL`), paths exceeding `fs::PATH_MAX` (`NAMETOOLONG`), invalid user
// pointers/mappings (`FAULT`), and embedded NUL bytes (`INVAL`).
[[nodiscard]] inline Result<void> copy_user_path(Paddr pt,
                                                 uapi::UserPtr<const char> path,
                                                 size_t len,
                                                 fs::PathBuf& out) noexcept {
    if(len == 0) {
        return std::unexpected(uapi::err::INVAL);
    }
    if(len > fs::PATH_MAX) {
        return std::unexpected(uapi::err::NAMETOOLONG);
    }
    if(!path) {
        return std::unexpected(uapi::err::FAULT);
    }

    char buf[fs::PATH_MAX]{};
    if(!vm::copy_from_user(pt, buf, user_vaddr(path), len)) {
        return std::unexpected(uapi::err::FAULT);
    }
    if(memchr(buf, '\0', len) != nullptr) {
        return std::unexpected(uapi::err::INVAL);
    }

    const bool assigned = out.assign(std::string_view{buf, len});
    SEELE_ASSERT(assigned, "copy_user_path: len <= fs::PATH_MAX failed PathBuf::assign()");
    return {};
}

}  // namespace syscall
