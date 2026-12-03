#pragma once

// Shared C-linkage (`extern "C"`) raw syscall declarations for kernel and
// user space.
//
// Pointer arguments cross the user/kernel boundary through `SEELE_USER_PTR(T)`:
//   - User space sees ordinary C pointers (`T*`).
//   - Kernel space (`SEELE_KERNEL`) sees `uapi::UserPtr<T>`, an opaque
//     register-width wrapper that cannot be dereferenced directly and must be
//     converted into a `Vaddr` for `vm::copy_from_user` / `vm::copy_to_user`.
//
// Both sides share the exact RV64 LP64D register ABI (`a0..a5` args, `a0`
// return value). Kernel code implements these declarations directly in
// `src/kernel/proc/syscall.cc`; user-space stubs are generated from
// `src/uapi/syscall_table.h` in `src/user/crt/syscall.cc`.

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "uapi/syscall.h"

#ifdef SEELE_KERNEL

namespace uapi {

// Opaque, non-dereferenceable user-space pointer passed across the syscall ABI.
// Holds the raw user virtual address with the same single-register layout as
// `T*`, while preventing accidental direct dereference in S-mode.
template <typename T>
class UserPtr {
public:
    using value_type = T;

    constexpr UserPtr() noexcept = default;

    explicit constexpr UserPtr(uintptr_t raw) noexcept : m_raw(raw) {}

    [[nodiscard]] constexpr uintptr_t raw() const noexcept {
        return m_raw;
    }

    [[nodiscard]] constexpr bool is_null() const noexcept {
        return m_raw == 0;
    }

    [[nodiscard]] explicit constexpr operator bool() const noexcept {
        return m_raw != 0;
    }

private:
    uintptr_t m_raw = 0;
};

static_assert(sizeof(UserPtr<void>) == sizeof(uintptr_t));
static_assert(alignof(UserPtr<void>) == alignof(uintptr_t));
static_assert(std::is_trivially_copyable_v<UserPtr<void>>);
static_assert(std::is_standard_layout_v<UserPtr<void>>);

}  // namespace uapi

#define SEELE_USER_PTR(T) uapi::UserPtr<T>

#else

#define SEELE_USER_PTR(T) T*

#endif

extern "C" {

    [[nodiscard]] int64_t sys_read(uint64_t fd, SEELE_USER_PTR(void) buf, size_t count) noexcept;
    [[nodiscard]] int64_t sys_write(uint64_t fd,
                                    SEELE_USER_PTR(const void) buf,
                                    size_t count) noexcept;
    [[noreturn]] void sys_exit() noexcept;
    [[noreturn]] void sys_exit_group(int64_t status) noexcept;
    void sys_sched_yield() noexcept;
    [[nodiscard]] uint64_t sys_getpid() noexcept;
    [[nodiscard]] uint64_t sys_gettid() noexcept;
    [[nodiscard]] int64_t sys_shutdown(uint16_t code) noexcept;
    [[nodiscard]] int64_t sys_close(uint64_t handle) noexcept;
    [[nodiscard]] int64_t sys_spawn(SEELE_USER_PTR(const char) name,
                                    size_t name_len,
                                    SEELE_USER_PTR(uint64_t) pid_out) noexcept;
    [[nodiscard]] int64_t sys_open_process(uint64_t pid) noexcept;
    [[nodiscard]] int64_t sys_wait(uint64_t handle,
                                   SEELE_USER_PTR(uapi::wait_status) status) noexcept;
    [[nodiscard]] int64_t sys_kill(uint64_t handle, int64_t exit_code) noexcept;
    [[nodiscard]] int64_t sys_thread_create(uintptr_t entry,
                                            uintptr_t user_sp,
                                            uint64_t arg) noexcept;
    [[nodiscard]] int64_t sys_proc_list(SEELE_USER_PTR(uapi::proc_info) buf,
                                        size_t capacity) noexcept;

}  // extern "C"
