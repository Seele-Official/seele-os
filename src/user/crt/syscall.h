#pragma once

// Thin C++ convenience wrappers over the exported `extern "C"` syscall ABI in
// `src/uapi/syscall_decl.h`. Raw callers may include `uapi/syscall_decl.h`
// directly; this header adds C++ defaults, `std::string_view`, and user-thread
// stack bootstrap.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string_view>

#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"
#include "util/result.h"
#include "util/unique_resource.h"

extern "C" [[noreturn]] void __user_thread_start(uint64_t frame_addr) noexcept;

namespace user::sys {

namespace detail {

struct thread_start_frame {
    void (*entry)(uint64_t);
    uint64_t arg;
};

static_assert(sizeof(thread_start_frame) == 16);

}  // namespace detail

[[nodiscard]] inline int64_t read(uint64_t fd, void* buf, size_t count) noexcept {
    return uapi::abi::sys_read(fd, buf, count);
}

[[nodiscard]] inline int64_t write(uint64_t fd, const void* buf, size_t count) noexcept {
    return uapi::abi::sys_write(fd, buf, count);
}

[[noreturn]] inline void thread_exit() noexcept {
    uapi::abi::sys_exit();
}

[[noreturn]] inline void exit(int64_t status) noexcept {
    uapi::abi::sys_exit_group(status);
}

inline void yield() noexcept {
    uapi::abi::sys_sched_yield();
}

[[nodiscard]] inline uint64_t getpid() noexcept {
    return uapi::abi::sys_getpid();
}

[[nodiscard]] inline uint64_t gettid() noexcept {
    return uapi::abi::sys_gettid();
}

[[nodiscard]] inline int64_t shutdown(uint16_t code = 0) noexcept {
    return uapi::abi::sys_shutdown(code);
}

[[nodiscard]] inline int64_t close(uint64_t handle) noexcept {
    return uapi::abi::sys_close(handle);
}

inline constexpr uint64_t INVALID_HANDLE = ~uint64_t{0};

struct HandleCloser {
    void operator() (uint64_t handle) const noexcept {
        (void)close(handle);
    }
};

using UniqueHandle = UniqueResource<uint64_t, HandleCloser, INVALID_HANDLE>;
static_assert(sizeof(UniqueHandle) == sizeof(uint64_t));

[[nodiscard]] inline Result<UniqueHandle> spawn(std::string_view name,
                                                uint64_t* pid_out = nullptr) noexcept {
    const int64_t res = uapi::abi::sys_spawn(name.data(), name.size(), pid_out);
    if(res < 0) {
        return std::unexpected(res);
    }
    return UniqueHandle{static_cast<uint64_t>(res)};
}

[[nodiscard]] inline Result<UniqueHandle> open_process(uint64_t pid) noexcept {
    const int64_t res = uapi::abi::sys_open_process(pid);
    if(res < 0) {
        return std::unexpected(res);
    }
    return UniqueHandle{static_cast<uint64_t>(res)};
}

[[nodiscard]] inline int64_t wait(uint64_t handle, uapi::wait_status* status = nullptr) noexcept {
    return uapi::abi::sys_wait(handle, status);
}

[[nodiscard]] inline int64_t kill(uint64_t handle, int64_t exit_code = -9) noexcept {
    return uapi::abi::sys_kill(handle, exit_code);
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

    return uapi::abi::sys_thread_create(reinterpret_cast<uintptr_t>(&__user_thread_start),
                                        reinterpret_cast<uintptr_t>(frame),
                                        reinterpret_cast<uintptr_t>(frame));
}

[[nodiscard]] inline int64_t proc_list(uapi::proc_info* buf, size_t capacity) noexcept {
    return uapi::abi::sys_proc_list(buf, capacity);
}

}  // namespace user::sys
