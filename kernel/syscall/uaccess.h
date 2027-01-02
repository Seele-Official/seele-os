#pragma once

// Common syscall boundary helpers for reading/writing user-space structs and
// paths without directly dereferencing user pointers (`sstatus.SUM == 0`).

#include <cstddef>
#include <expected>
#include <limits>
#include <span>
#include <type_traits>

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
#include "util/path.h"
#include "util/result.h"
#include "util/unique_ptr.h"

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

// Copy `count` user-space structs starting at `ptr` into a kernel-owned array.
// An empty request returns an empty `UniquePtr`; invalid user pointers or
// mappings fail with `FAULT`, and allocation failure or byte-size overflow
// fails with `NOMEM`.
template <typename T>
[[nodiscard]] inline Result<UniquePtr<T[]>> copy_user_struct(Paddr pt,
                                                             uapi::UserPtr<const T> ptr,
                                                             size_t count) noexcept {
    static_assert(std::is_trivially_copyable_v<T>,
                  "copy_user_struct requires a trivially copyable wire type");
    if(count == 0) {
        return UniquePtr<T[]>{};
    }
    if(!ptr) {
        return std::unexpected(uapi::err::FAULT);
    }
    if(count > std::numeric_limits<size_t>::max() / sizeof(T)) {
        return std::unexpected(uapi::err::NOMEM);
    }
    UniquePtr<T[]> out = try_make_unique<T[]>(count);
    if(!out) {
        return std::unexpected(uapi::err::NOMEM);
    }
    if(!vm::copy_from_user(pt, out.get(), user_vaddr(ptr), count * sizeof(T))) {
        return std::unexpected(uapi::err::FAULT);
    }
    return out;
}

// Return true if `ptr` is non-null and `[ptr, ptr + size)` is mapped readable
// and writable in the user address space of `pt`.
template <typename T>
[[nodiscard]] inline bool is_user_writable(Paddr pt, uapi::UserPtr<T> ptr, size_t size) noexcept {
    return !ptr.is_null() &&
           vm::u::is_mapped(pt, user_vaddr(ptr), size, riscv::PTE_R | riscv::PTE_W);
}

template <typename T>
[[nodiscard]] inline Result<void> copy_to_user_struct(Paddr pt,
                                                      uapi::UserPtr<T> ptr,
                                                      const T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>,
                  "copy_to_user_struct requires a trivially copyable wire type");
    if(!is_user_writable(pt, ptr, sizeof(T))) {
        return std::unexpected(uapi::err::FAULT);
    }
    if(!vm::copy_to_user(pt, user_vaddr(ptr), &value, sizeof(T))) {
        return std::unexpected(uapi::err::FAULT);
    }
    return {};
}

// Copy and return a user path slice `[path, path + len)`, rejecting empty
// paths (`INVAL`), paths exceeding `fs::PATH_MAX` (`NAMETOOLONG`), invalid user
// pointers/mappings (`FAULT`), and embedded NUL bytes (`INVAL`).
[[nodiscard]] inline Result<Path> copy_user_path(Paddr pt,
                                                 uapi::UserPtr<const char> path,
                                                 size_t len) noexcept {
    if(len == 0) {
        return std::unexpected(uapi::err::INVAL);
    }
    if(len > fs::PATH_MAX) {
        return std::unexpected(uapi::err::NAMETOOLONG);
    }
    if(!path) {
        return std::unexpected(uapi::err::FAULT);
    }

    bool copied = false;
    auto built = Path::build(len, [&](std::span<char> dst) noexcept -> size_t {
        copied = vm::copy_from_user(pt, dst.data(), user_vaddr(path), dst.size());
        return copied ? dst.size() : 0;
    });
    if(!copied) {
        return std::unexpected(uapi::err::FAULT);
    }
    return built.transform_error(fs::to_vfs_error);
}

}  // namespace syscall
