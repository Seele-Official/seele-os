#pragma once

// Shared kernel <-> user-space ABI definitions: RISC-V syscall numbers,
// standard file descriptors, and negative errno return values.
//
// Calling convention (standard RISC-V Linux ABI):
//   a7      syscall number
//   a0..a5  arguments
//   a0      signed 64-bit return value (>= 0 on success, negative err::* on error)

#include <cstddef>
#include <cstdint>

#include "util/enum.h"

namespace uapi {

namespace sys {

// Linux RISC-V asm-generic standard syscall numbers for identical-semantics
// primitives.
inline constexpr uint64_t READ = 63;
inline constexpr uint64_t WRITE = 64;
inline constexpr uint64_t EXIT = 93;          // per-thread exit()
inline constexpr uint64_t EXIT_GROUP = 94;    // whole-process exit(code)
inline constexpr uint64_t SCHED_YIELD = 124;  // yield()
inline constexpr uint64_t GETPID = 172;       // getpid()
inline constexpr uint64_t GETTID = 178;       // gettid()

// seele-os handle-oriented custom extension range (>= 1000).
inline constexpr uint64_t SHUTDOWN = 1000;       // shutdown(code)
inline constexpr uint64_t CLOSE = 1001;          // close(handle) -> 0
inline constexpr uint64_t SPAWN = 1002;          // spawn(name, name_len, pid_out*) -> handle
inline constexpr uint64_t OPEN_PROCESS = 1003;   // open_process(pid) -> handle
inline constexpr uint64_t WAIT = 1004;           // wait(handle, wait_status*) -> 0
inline constexpr uint64_t KILL = 1005;           // kill(handle, exit_code) -> 0
inline constexpr uint64_t THREAD_CREATE = 1006;  // thread_create(entry, user_sp, arg) -> tid
inline constexpr uint64_t PROC_LIST = 1007;      // proc_list(proc_info*, capacity) -> count

}  // namespace sys

inline constexpr uint64_t STDIN_FD = 0;
inline constexpr uint64_t STDOUT_FD = 1;
inline constexpr uint64_t STDERR_FD = 2;

// First dynamically allocated handle ID; 0..2 stay reserved for standard I/O.
inline constexpr uint64_t HANDLE_BASE = 3;

// Maximum process name buffer size (including terminating NUL byte).
inline constexpr size_t PROC_NAME_MAX = 24;

// Wire-format process lifecycle state reported by `PROC_LIST`.
enum class[[= enum_format{}]] ProcState : uint32_t {
    Alive[[= enum_label{"alive"}]] = 0,
    Exiting[[= enum_label{"exiting"}]] = 1,
    Exited[[= enum_label{"exited"}]] = 2,
};

// Final process termination status returned by `WAIT`.
struct wait_status {
    int64_t code;  // status passed to EXIT_GROUP/KILL, 0 on thread-only exit, or -1 on fault
    uint64_t fault_cause;  // 0 on normal exit; scause on unhandled user fault
};

static_assert(sizeof(wait_status) == 16);

// Snapshot record for one registered process returned by `PROC_LIST`.
struct proc_info {
    uint64_t pid;
    uint32_t state;  // uapi::ProcState value
    uint32_t thread_count;
    char name[PROC_NAME_MAX];  // NUL-terminated
};

static_assert(sizeof(proc_info) == 40);

namespace err {

inline constexpr int64_t PERM = -1;          // EPERM: operation not permitted
inline constexpr int64_t NOENT = -2;         // ENOENT: no such file, directory, or program
inline constexpr int64_t SRCH = -3;          // ESRCH: no such process
inline constexpr int64_t INTR = -4;          // EINTR: interrupted system call
inline constexpr int64_t IO = -5;            // EIO: I/O error
inline constexpr int64_t BADF = -9;          // EBADF: invalid file descriptor or handle
inline constexpr int64_t NOMEM = -12;        // ENOMEM: out of memory
inline constexpr int64_t ACCES = -13;        // EACCES: permission denied
inline constexpr int64_t FAULT = -14;        // EFAULT: invalid or inaccessible user buffer
inline constexpr int64_t BUSY = -16;         // EBUSY: device or resource busy
inline constexpr int64_t EXIST = -17;        // EEXIST: file or directory already exists
inline constexpr int64_t XDEV = -18;         // EXDEV: cross-device link or rename
inline constexpr int64_t NODEV = -19;        // ENODEV: backing device not attached
inline constexpr int64_t NOTDIR = -20;       // ENOTDIR: not a directory
inline constexpr int64_t ISDIR = -21;        // EISDIR: is a directory
inline constexpr int64_t INVAL = -22;        // EINVAL: invalid argument
inline constexpr int64_t MFILE = -24;        // EMFILE: per-process handle table full
inline constexpr int64_t NOSPC = -28;        // ENOSPC: no space left on device
inline constexpr int64_t ROFS = -30;         // EROFS: read-only filesystem
inline constexpr int64_t NAMETOOLONG = -36;  // ENAMETOOLONG: path or name too long
inline constexpr int64_t NOSYS = -38;        // ENOSYS: unimplemented syscall number
inline constexpr int64_t NOTEMPTY = -39;     // ENOTEMPTY: directory not empty
inline constexpr int64_t NOTSUP = -95;       // EOPNOTSUPP: operation not supported

}  // namespace err

}  // namespace uapi
