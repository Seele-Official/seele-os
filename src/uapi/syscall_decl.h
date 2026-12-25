#pragma once

// Shared C-linkage (`extern "C"`) raw syscall declarations for kernel and
// user space, grouped in `uapi::abi` and annotated with `uapi::syscall_nr`.
//
// Pointer arguments cross the user/kernel boundary through `USER_PTR(T)`
// (defined in `src/uapi/syscall.h`):
//   - User space sees ordinary C pointers (`T*`).
//   - Kernel space (`SEELE_KERNEL`) sees `uapi::UserPtr<T>`, an opaque
//     register-width wrapper that cannot be dereferenced directly and must be
//     converted into a `Vaddr` for `vm::copy_from_user` / `vm::copy_to_user`.
//
// Both sides share the exact RV64 LP64D register ABI (`a0..a5` args, `a0`
// return value). `src/uapi/syscall_table.h` reflects over `uapi::abi` to
// discover every syscall's number, symbol, name, and ABI signature:
//   - Kernel code implements `uapi::abi::sys_*` in `src/kernel/syscall/`.
//   - User-space `ecall` stubs are emitted in `src/user/crt/syscall.cc`.

#include <cstddef>
#include <cstdint>

#include "uapi/syscall.h"

namespace uapi {

// C++26 reflection annotation binding a syscall declaration in `uapi::abi` to
// its ABI syscall number (`uapi::sys::*`).
struct syscall_nr {
    uint64_t value;
};

}  // namespace uapi

namespace uapi::abi {

extern "C" {

    [[= uapi::syscall_nr{uapi::sys::READ}]] [[nodiscard]] int64_t sys_read(uapi::Fd fd,
                                                                           USER_PTR(void) buf,
                                                                           size_t count) noexcept;

    [[= uapi::syscall_nr{uapi::sys::WRITE}]] [[nodiscard]] int64_t
        sys_write(uapi::Fd fd, USER_PTR(const void) buf, size_t count) noexcept;

    [[= uapi::syscall_nr{uapi::sys::PREAD}]] [[nodiscard]] int64_t
        sys_pread(uapi::Fd fd, USER_PTR(void) buf, size_t count, int64_t offset) noexcept;

    [[= uapi::syscall_nr{uapi::sys::PWRITE}]] [[nodiscard]] int64_t
        sys_pwrite(uapi::Fd fd, USER_PTR(const void) buf, size_t count, int64_t offset) noexcept;

    [[= uapi::syscall_nr{uapi::sys::LSEEK}]] [[nodiscard]] int64_t
        sys_lseek(uapi::Fd fd, int64_t offset, uint32_t whence) noexcept;

    [[= uapi::syscall_nr{uapi::sys::CLOSE}]] [[nodiscard]] int64_t sys_close(uapi::Fd fd) noexcept;

    [[= uapi::syscall_nr{uapi::sys::DUP}]] [[nodiscard]] int64_t sys_dup(uapi::Fd oldfd) noexcept;

    [[= uapi::syscall_nr{uapi::sys::DUP2}]] [[nodiscard]] int64_t sys_dup2(uapi::Fd oldfd,
                                                                           uapi::Fd newfd) noexcept;

    [[= uapi::syscall_nr{uapi::sys::OPEN}]] [[nodiscard]] int64_t sys_open(USER_PTR(const char)
                                                                               path,
                                                                           size_t path_len,
                                                                           uint32_t flags,
                                                                           uint32_t mode) noexcept;

    [[= uapi::syscall_nr{uapi::sys::MKDIR}]] [[nodiscard]] int64_t
        sys_mkdir(USER_PTR(const char) path, size_t path_len, uint32_t mode) noexcept;

    [[= uapi::syscall_nr{uapi::sys::STAT}]] [[nodiscard]] int64_t sys_stat(USER_PTR(const char)
                                                                               path,
                                                                           size_t path_len,
                                                                           USER_PTR(uapi::stat_info)
                                                                               out) noexcept;

    [[= uapi::syscall_nr{uapi::sys::FSTAT}]] [[nodiscard]] int64_t
        sys_fstat(uapi::Fd fd, USER_PTR(uapi::stat_info) out) noexcept;

    [[= uapi::syscall_nr{uapi::sys::READDIR}]] [[nodiscard]] int64_t
        sys_readdir(uapi::Fd fd, USER_PTR(uapi::dir_entry) buf, size_t capacity) noexcept;

    [[= uapi::syscall_nr{uapi::sys::REMOVE}]] [[nodiscard]] int64_t
        sys_remove(USER_PTR(const char) path, size_t path_len) noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::RENAME}]] [[nodiscard]] int64_t sys_rename(USER_PTR(const char) old_path,
                                                              size_t old_len,
                                                              USER_PTR(const char) new_path,
                                                              size_t new_len) noexcept;

    [[= uapi::syscall_nr{uapi::sys::TRUNCATE}]] [[nodiscard]] int64_t
        sys_truncate(USER_PTR(const char) path, size_t path_len, int64_t length) noexcept;

    [[= uapi::syscall_nr{uapi::sys::FTRUNCATE}]] [[nodiscard]] int64_t
        sys_ftruncate(uapi::Fd fd, int64_t length) noexcept;

    [[= uapi::syscall_nr{uapi::sys::CHDIR}]] [[nodiscard]] int64_t
        sys_chdir(USER_PTR(const char) path, size_t path_len) noexcept;

    [[= uapi::syscall_nr{uapi::sys::GETCWD}]] [[nodiscard]] int64_t
        sys_getcwd(USER_PTR(char) buf, size_t size) noexcept;

    [[= uapi::syscall_nr{uapi::sys::EXIT}]] [[noreturn]] void sys_exit() noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::EXIT_GROUP}]] [[noreturn]] void sys_exit_group(int64_t status) noexcept;

    [[= uapi::syscall_nr{uapi::sys::SCHED_YIELD}]] void sys_sched_yield() noexcept;

    [[= uapi::syscall_nr{uapi::sys::GETPID}]] [[nodiscard]] uint64_t sys_getpid() noexcept;

    [[= uapi::syscall_nr{uapi::sys::GETTID}]] [[nodiscard]] uint64_t sys_gettid() noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::SHUTDOWN}]] [[nodiscard]] int64_t sys_shutdown(uint16_t code) noexcept;

    [[= uapi::syscall_nr{uapi::sys::SPAWN}]] [[nodiscard]] int64_t
        sys_spawn(USER_PTR(const char) path,
                  size_t path_len,
                  USER_PTR(const uapi::spawn_opts) opts) noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::OPEN_PROCESS}]] [[nodiscard]] int64_t sys_open_process(uint64_t pid) noexcept;

    [[= uapi::syscall_nr{uapi::sys::WAIT}]] [[nodiscard]] int64_t
        sys_wait(uapi::Fd fd, USER_PTR(uapi::wait_status) status) noexcept;

    [[= uapi::syscall_nr{
        uapi::sys::KILL}]] [[nodiscard]] int64_t sys_kill(uapi::Fd fd, int64_t exit_code) noexcept;

    [[= uapi::syscall_nr{uapi::sys::THREAD_CREATE}]] [[nodiscard]] int64_t
        sys_thread_create(uintptr_t entry, uintptr_t user_sp, uint64_t arg) noexcept;

    [[= uapi::syscall_nr{uapi::sys::PROC_LIST}]] [[nodiscard]] int64_t
        sys_proc_list(USER_PTR(uapi::proc_info) buf, size_t capacity) noexcept;

}  // extern "C"

}  // namespace uapi::abi
