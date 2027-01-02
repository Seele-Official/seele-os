#pragma once

// Thin C++ convenience wrappers over the exported `extern "C"` syscall ABI in
// `libs/uapi/syscall_decl.h`. Raw callers may include `uapi/syscall_decl.h`
// directly; this header adds C++ defaults, `PathView`/`Path`, `UniqueFd`,
// and user-thread stack bootstrap.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string_view>

#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"
#include "util/path.h"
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

struct FdCloser {
    void operator() (uapi::Fd fd) const noexcept {
        (void)uapi::abi::sys_close(fd);
    }
};

using UniqueFd = UniqueResource<uapi::Fd, FdCloser, uapi::INVALID_FD>;
static_assert(sizeof(UniqueFd) == sizeof(uapi::Fd));

[[nodiscard]] inline int64_t read(uapi::Fd fd, void* buf, size_t count) noexcept {
    return uapi::abi::sys_read(fd, buf, count);
}

[[nodiscard]] inline int64_t write(uapi::Fd fd, const void* buf, size_t count) noexcept {
    return uapi::abi::sys_write(fd, buf, count);
}

[[nodiscard]] inline int64_t pread(uapi::Fd fd, void* buf, size_t count, int64_t offset) noexcept {
    return uapi::abi::sys_pread(fd, buf, count, offset);
}

[[nodiscard]] inline int64_t
    pwrite(uapi::Fd fd, const void* buf, size_t count, int64_t offset) noexcept {
    return uapi::abi::sys_pwrite(fd, buf, count, offset);
}

[[nodiscard]] inline int64_t lseek(uapi::Fd fd, int64_t offset, uint32_t whence) noexcept {
    return uapi::abi::sys_lseek(fd, offset, whence);
}

[[nodiscard]] inline int64_t close(uapi::Fd fd) noexcept {
    return uapi::abi::sys_close(fd);
}

[[nodiscard]] inline Result<UniqueFd> dup(uapi::Fd oldfd) noexcept {
    const int64_t res = uapi::abi::sys_dup(oldfd);
    if(res < 0) {
        return std::unexpected(res);
    }
    return UniqueFd{static_cast<uapi::Fd>(res)};
}

[[nodiscard]] inline int64_t dup2(uapi::Fd oldfd, uapi::Fd newfd) noexcept {
    return uapi::abi::sys_dup2(oldfd, newfd);
}

[[nodiscard]] inline Result<UniqueFd> open(PathView path,
                                           uint32_t flags,
                                           uint32_t mode = uapi::MODE_DEFAULT_FILE) noexcept {
    const int64_t res = uapi::abi::sys_open(path.data(), path.size(), flags, mode);
    if(res < 0) {
        return std::unexpected(res);
    }
    return UniqueFd{static_cast<uapi::Fd>(res)};
}

[[nodiscard]] inline int64_t mkdir(PathView path, uint32_t mode = uapi::MODE_DEFAULT_DIR) noexcept {
    return uapi::abi::sys_mkdir(path.data(), path.size(), mode);
}

[[nodiscard]] inline int64_t stat(PathView path, uapi::stat_info* out) noexcept {
    return uapi::abi::sys_stat(path.data(), path.size(), out);
}

[[nodiscard]] inline int64_t fstat(uapi::Fd fd, uapi::stat_info* out) noexcept {
    return uapi::abi::sys_fstat(fd, out);
}

[[nodiscard]] inline int64_t readdir(uapi::Fd fd, uapi::dir_entry* buf, size_t capacity) noexcept {
    return uapi::abi::sys_readdir(fd, buf, capacity);
}

[[nodiscard]] inline int64_t remove(PathView path) noexcept {
    return uapi::abi::sys_remove(path.data(), path.size());
}

[[nodiscard]] inline int64_t rename(PathView old_path, PathView new_path) noexcept {
    return uapi::abi::sys_rename(old_path.data(),
                                 old_path.size(),
                                 new_path.data(),
                                 new_path.size());
}

[[nodiscard]] inline int64_t truncate(PathView path, int64_t length) noexcept {
    return uapi::abi::sys_truncate(path.data(), path.size(), length);
}

[[nodiscard]] inline int64_t ftruncate(uapi::Fd fd, int64_t length) noexcept {
    return uapi::abi::sys_ftruncate(fd, length);
}

[[nodiscard]] inline int64_t chdir(PathView path) noexcept {
    return uapi::abi::sys_chdir(path.data(), path.size());
}

[[nodiscard]] inline int64_t getcwd(char* buf, size_t size) noexcept {
    return uapi::abi::sys_getcwd(buf, size);
}

[[nodiscard]] inline Result<Path> getcwd() noexcept {
    static_assert(Path::CAPACITY == uapi::PATH_MAX);
    char buf[uapi::PATH_MAX + 1]{};
    const int64_t len = uapi::abi::sys_getcwd(buf, sizeof(buf));
    if(len < 0) {
        return std::unexpected(len);
    }
    if(len == 0 || static_cast<size_t>(len) > sizeof(buf) || buf[len - 1] != '\0') {
        return std::unexpected(uapi::err::INVAL);
    }
    auto built = Path::from(std::string_view{buf, static_cast<size_t>(len - 1)});
    if(!built.has_value()) {
        return std::unexpected(uapi::err::INVAL);
    }
    return *built;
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

[[nodiscard]] inline Result<UniqueFd> spawn(PathView path) noexcept {
    const int64_t res = uapi::abi::sys_spawn(path.data(), path.size(), nullptr);
    if(res < 0) {
        return std::unexpected(res);
    }
    return UniqueFd{static_cast<uapi::Fd>(res)};
}

[[nodiscard]] inline Result<UniqueFd> spawn(PathView path, const uapi::spawn_opts* opts) noexcept {
    const int64_t res = uapi::abi::sys_spawn(path.data(), path.size(), opts);
    if(res < 0) {
        return std::unexpected(res);
    }
    return UniqueFd{static_cast<uapi::Fd>(res)};
}

[[nodiscard]] inline Result<UniqueFd> spawn(PathView path, const uapi::spawn_opts& opts) noexcept {
    return spawn(path, &opts);
}

[[nodiscard]] inline Result<UniqueFd> spawn(PathView path, uint64_t* pid_out) noexcept {
    if(pid_out == nullptr) {
        return spawn(path);
    }
    const uapi::spawn_opts opts{
        .argv = nullptr,
        .argc = 0,
        .fd_map = nullptr,
        .fd_map_count = 0,
        .pid_out = pid_out,
    };
    return spawn(path, &opts);
}

[[nodiscard]] inline Result<UniqueFd> open_process(uint64_t pid) noexcept {
    const int64_t res = uapi::abi::sys_open_process(pid);
    if(res < 0) {
        return std::unexpected(res);
    }
    return UniqueFd{static_cast<uapi::Fd>(res)};
}

[[nodiscard]] inline int64_t wait(uapi::Fd fd, uapi::wait_status* status = nullptr) noexcept {
    return uapi::abi::sys_wait(fd, status);
}

[[nodiscard]] inline int64_t kill(uapi::Fd fd, int64_t exit_code = -9) noexcept {
    return uapi::abi::sys_kill(fd, exit_code);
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
