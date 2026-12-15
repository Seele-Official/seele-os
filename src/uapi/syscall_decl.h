#pragma once

// Shared C-linkage (`extern "C"`) raw syscall declarations for kernel and
// user space, grouped in `uapi::abi` and annotated with `uapi::syscall_nr`.
//
// Pointer arguments cross the user/kernel boundary through `USER_PTR(T)`:
//   - User space sees ordinary C pointers (`T*`).
//   - Kernel space (`SEELE_KERNEL`) sees `uapi::UserPtr<T>`, an opaque
//     register-width wrapper that cannot be dereferenced directly and must be
//     converted into a `Vaddr` for `vm::copy_from_user` / `vm::copy_to_user`.
//
// Both sides share the exact RV64 LP64D register ABI (`a0..a5` args, `a0`
// return value). `src/uapi/syscall_table.h` reflects over `uapi::abi` to
// discover every syscall's number, symbol, name, and ABI signature:
//   - Kernel code implements `uapi::abi::sys_*` in `src/kernel/proc/syscall.cc`.
//   - User-space `ecall` stubs are emitted in `src/user/crt/syscall.cc`.

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "uapi/syscall.h"

namespace uapi {

// C++26 reflection annotation binding a syscall declaration in `uapi::abi` to
// its ABI syscall number (`uapi::sys::*`).
struct syscall_nr {
    uint64_t value;
};

#ifdef SEELE_KERNEL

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

#endif

}  // namespace uapi

#ifdef SEELE_KERNEL
#define USER_PTR(T) uapi::UserPtr<T>
#else
#define USER_PTR(T) T*
#endif

namespace uapi::abi {

extern "C" {

    [[= uapi::syscall_nr{uapi::sys::READ}]] [[nodiscard]] int64_t sys_read(uint64_t fd,
                                                                           USER_PTR(void) buf,
                                                                           size_t count) noexcept;

    [[= uapi::syscall_nr{uapi::sys::WRITE}]] [[nodiscard]] int64_t
        sys_write(uint64_t fd, USER_PTR(const void) buf, size_t count) noexcept;

    [[= uapi::syscall_nr{uapi::sys::EXIT}]] [[noreturn]] void sys_exit() noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::EXIT_GROUP}]] [[noreturn]] void sys_exit_group(int64_t status) noexcept;

    [[= uapi::syscall_nr{uapi::sys::SCHED_YIELD}]] void sys_sched_yield() noexcept;

    [[= uapi::syscall_nr{uapi::sys::GETPID}]] [[nodiscard]] uint64_t sys_getpid() noexcept;

    [[= uapi::syscall_nr{uapi::sys::GETTID}]] [[nodiscard]] uint64_t sys_gettid() noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::SHUTDOWN}]] [[nodiscard]] int64_t sys_shutdown(uint16_t code) noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::CLOSE}]] [[nodiscard]] int64_t sys_close(uint64_t handle) noexcept;

    [[= uapi::syscall_nr{uapi::sys::SPAWN}]] [[nodiscard]] int64_t
        sys_spawn(USER_PTR(const char) name, size_t name_len, USER_PTR(uint64_t) pid_out) noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::OPEN_PROCESS}]] [[nodiscard]] int64_t sys_open_process(uint64_t pid) noexcept;

    [[= uapi::syscall_nr{uapi::sys::WAIT}]] [[nodiscard]] int64_t
        sys_wait(uint64_t handle, USER_PTR(uapi::wait_status) status) noexcept;

    [[= uapi::syscall_nr{uapi::sys::KILL}]] [[nodiscard]] int64_t
        sys_kill(uint64_t handle, int64_t exit_code) noexcept;

    [[= uapi::syscall_nr{uapi::sys::THREAD_CREATE}]] [[nodiscard]] int64_t
        sys_thread_create(uintptr_t entry, uintptr_t user_sp, uint64_t arg) noexcept;

    [[= uapi::syscall_nr{uapi::sys::PROC_LIST}]] [[nodiscard]] int64_t
        sys_proc_list(USER_PTR(uapi::proc_info) buf, size_t capacity) noexcept;

}  // extern "C"

}  // namespace uapi::abi
