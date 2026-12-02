#pragma once

// Minimal RISC-V U-mode syscall wrappers over `src/uapi/syscall.h`.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "uapi/syscall.h"

extern "C" [[noreturn]] void __user_thread_start(uint64_t frame_addr) noexcept;

namespace user::sys {

namespace detail {

struct thread_start_frame {
    void (*entry)(uint64_t);
    uint64_t arg;
};

static_assert(sizeof(thread_start_frame) == 16);

inline int64_t ecall0(uint64_t number) noexcept {
    register uint64_t a0 asm("a0");
    register uint64_t a7 asm("a7") = number;
    asm volatile("ecall" : "=r"(a0) : "r"(a7) : "memory");
    return static_cast<int64_t>(a0);
}

inline int64_t ecall1(uint64_t number, uint64_t arg0) noexcept {
    register uint64_t a0 asm("a0") = arg0;
    register uint64_t a7 asm("a7") = number;
    asm volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
    return static_cast<int64_t>(a0);
}

inline int64_t ecall2(uint64_t number, uint64_t arg0, uint64_t arg1) noexcept {
    register uint64_t a0 asm("a0") = arg0;
    register uint64_t a1 asm("a1") = arg1;
    register uint64_t a7 asm("a7") = number;
    asm volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
    return static_cast<int64_t>(a0);
}

inline int64_t ecall3(uint64_t number, uint64_t arg0, uint64_t arg1, uint64_t arg2) noexcept {
    register uint64_t a0 asm("a0") = arg0;
    register uint64_t a1 asm("a1") = arg1;
    register uint64_t a2 asm("a2") = arg2;
    register uint64_t a7 asm("a7") = number;
    asm volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) : "memory");
    return static_cast<int64_t>(a0);
}

}  // namespace detail

[[nodiscard]] inline int64_t read(uint64_t fd, void* buf, size_t count) noexcept {
    return detail::ecall3(uapi::sys::READ,
                          fd,
                          reinterpret_cast<uintptr_t>(buf),
                          static_cast<uint64_t>(count));
}

[[nodiscard]] inline int64_t write(uint64_t fd, const void* buf, size_t count) noexcept {
    return detail::ecall3(uapi::sys::WRITE,
                          fd,
                          reinterpret_cast<uintptr_t>(buf),
                          static_cast<uint64_t>(count));
}

[[noreturn]] inline void thread_exit() noexcept {
    (void)detail::ecall0(uapi::sys::EXIT);
    while(true) {}
}

[[noreturn]] inline void exit(int64_t status) noexcept {
    (void)detail::ecall1(uapi::sys::EXIT_GROUP, static_cast<uint64_t>(status));
    while(true) {}
}

inline void yield() noexcept {
    (void)detail::ecall0(uapi::sys::SCHED_YIELD);
}

[[nodiscard]] inline uint64_t getpid() noexcept {
    return static_cast<uint64_t>(detail::ecall0(uapi::sys::GETPID));
}

[[nodiscard]] inline uint64_t gettid() noexcept {
    return static_cast<uint64_t>(detail::ecall0(uapi::sys::GETTID));
}

[[nodiscard]] inline int64_t shutdown(uint16_t code = 0) noexcept {
    return detail::ecall1(uapi::sys::SHUTDOWN, static_cast<uint64_t>(code));
}

[[nodiscard]] inline int64_t close(uint64_t handle) noexcept {
    return detail::ecall1(uapi::sys::CLOSE, handle);
}

[[nodiscard]] inline int64_t spawn(std::string_view name, uint64_t* pid_out = nullptr) noexcept {
    return detail::ecall3(uapi::sys::SPAWN,
                          reinterpret_cast<uintptr_t>(name.data()),
                          static_cast<uint64_t>(name.size()),
                          reinterpret_cast<uintptr_t>(pid_out));
}

[[nodiscard]] inline int64_t open_process(uint64_t pid) noexcept {
    return detail::ecall1(uapi::sys::OPEN_PROCESS, pid);
}

[[nodiscard]] inline int64_t wait(uint64_t handle, uapi::wait_status* status = nullptr) noexcept {
    return detail::ecall2(uapi::sys::WAIT, handle, reinterpret_cast<uintptr_t>(status));
}

[[nodiscard]] inline int64_t kill(uint64_t handle, int64_t exit_code = -9) noexcept {
    return detail::ecall2(uapi::sys::KILL, handle, static_cast<uint64_t>(exit_code));
}

// Spawn a new thread in the current process on `[..., stack_top)`. Stashes
// `(entry, arg)` in a 16-byte bootstrap frame at the top of the new stack so
// returning from `entry` automatically exits the thread via `thread_exit()`.
[[nodiscard]] inline int64_t thread_create(void (*entry)(uint64_t),
                                           void* stack_top,
                                           uint64_t arg = 0) noexcept {
    const auto sp = reinterpret_cast<uintptr_t>(stack_top);
    if(entry == nullptr || sp < sizeof(detail::thread_start_frame) || (sp % 16) != 0) {
        return uapi::err::INVAL;
    }

    auto* const frame =
        reinterpret_cast<detail::thread_start_frame*>(sp - sizeof(detail::thread_start_frame));
    *frame = detail::thread_start_frame{entry, arg};

    return detail::ecall3(uapi::sys::THREAD_CREATE,
                          reinterpret_cast<uintptr_t>(&__user_thread_start),
                          reinterpret_cast<uintptr_t>(frame),
                          reinterpret_cast<uintptr_t>(frame));
}

[[nodiscard]] inline int64_t proc_list(uapi::proc_info* buf, size_t capacity) noexcept {
    return detail::ecall2(uapi::sys::PROC_LIST,
                          reinterpret_cast<uintptr_t>(buf),
                          static_cast<uint64_t>(capacity));
}

}  // namespace user::sys
