#pragma once

// Shared kernel <-> user-space ABI definitions: RISC-V syscall numbers,
// file descriptors, open/seek/mode flags, wire structs, and negative errno
// return values.
//
// Calling convention (standard RISC-V Linux ABI):
//   a7      syscall number
//   a0..a5  arguments
//   a0      signed 64-bit return value (>= 0 on success, negative err::* on error)

#include <cstddef>
#include <cstdint>
#ifdef SEELE_HOST
#include <cstdio>
#undef SEEK_SET
#undef SEEK_CUR
#undef SEEK_END
#endif
#include <type_traits>

#include "util/enum.h"

namespace uapi {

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

namespace uapi {

namespace sys {

// Linux RISC-V asm-generic standard syscall numbers for identical-semantics
// primitives.
inline constexpr uint64_t GETCWD = 17;        // getcwd(buf*, size) -> len (incl. NUL)
inline constexpr uint64_t DUP = 23;           // dup(oldfd) -> newfd
inline constexpr uint64_t CHDIR = 49;         // chdir(path*, len) -> 0
inline constexpr uint64_t CLOSE = 57;         // close(fd) -> 0
inline constexpr uint64_t LSEEK = 62;         // lseek(fd, offset, whence) -> new_offset
inline constexpr uint64_t READ = 63;          // read(fd, buf*, count) -> bytes
inline constexpr uint64_t WRITE = 64;         // write(fd, buf*, count) -> bytes
inline constexpr uint64_t PREAD = 67;         // pread(fd, buf*, count, offset) -> bytes
inline constexpr uint64_t PWRITE = 68;        // pwrite(fd, buf*, count, offset) -> bytes
inline constexpr uint64_t EXIT = 93;          // per-thread exit()
inline constexpr uint64_t EXIT_GROUP = 94;    // whole-process exit(code)
inline constexpr uint64_t SCHED_YIELD = 124;  // yield()
inline constexpr uint64_t GETPID = 172;       // getpid()
inline constexpr uint64_t GETTID = 178;       // gettid()

// seele-os native extension range (>= 1000).
inline constexpr uint64_t SHUTDOWN = 1000;       // shutdown(code)
inline constexpr uint64_t SPAWN = 1002;          // spawn(path*, path_len, opts*) -> fd
inline constexpr uint64_t OPEN_PROCESS = 1003;   // open_process(pid) -> fd
inline constexpr uint64_t WAIT = 1004;           // wait(fd, wait_status*) -> 0
inline constexpr uint64_t KILL = 1005;           // kill(fd, exit_code) -> 0
inline constexpr uint64_t THREAD_CREATE = 1006;  // thread_create(entry, user_sp, arg) -> tid
inline constexpr uint64_t PROC_LIST = 1007;      // proc_list(proc_info*, capacity) -> count
inline constexpr uint64_t DUP2 = 1008;           // dup2(oldfd, newfd) -> newfd
inline constexpr uint64_t OPEN = 1009;           // open(path*, len, flags, mode) -> fd
inline constexpr uint64_t MKDIR = 1010;          // mkdir(path*, len, mode) -> 0
inline constexpr uint64_t STAT = 1011;           // stat(path*, len, stat_info*) -> 0
inline constexpr uint64_t FSTAT = 1012;          // fstat(fd, stat_info*) -> 0
inline constexpr uint64_t READDIR = 1013;        // readdir(fd, dir_entry*, capacity) -> count
inline constexpr uint64_t REMOVE = 1014;         // remove(path*, len) -> 0
inline constexpr uint64_t RENAME = 1015;         // rename(old*, old_len, new*, new_len) -> 0
inline constexpr uint64_t TRUNCATE = 1016;       // truncate(path*, len, length) -> 0
inline constexpr uint64_t FTRUNCATE = 1017;      // ftruncate(fd, length) -> 0

}  // namespace sys

using Fd = int32_t;
inline constexpr Fd INVALID_FD = -1;
inline constexpr Fd STDIN_FD = 0;
inline constexpr Fd STDOUT_FD = 1;
inline constexpr Fd STDERR_FD = 2;

// Path, process, and spawn argument limits.
inline constexpr size_t PROC_NAME_MAX = 24;
inline constexpr size_t NAME_MAX = 64;
inline constexpr size_t PATH_MAX = 256;
inline constexpr size_t MAX_ARGC = 32;
inline constexpr size_t MAX_ARG_BYTES = 4096;

// Open flags (`sys_open`); low bits align with `fs::OpenMode`.
inline constexpr uint32_t O_RDONLY = 0x0U;
inline constexpr uint32_t O_WRONLY = 0x1U;
inline constexpr uint32_t O_RDWR = 0x2U;
inline constexpr uint32_t O_ACCMODE = 0x3U;
inline constexpr uint32_t O_TRUNC = 0x10U;
inline constexpr uint32_t O_APPEND = 0x20U;
inline constexpr uint32_t O_RMCLOSE = 0x40U;
inline constexpr uint32_t O_CREAT = 0x100U;
inline constexpr uint32_t O_EXCL = 0x200U;

// Seek whence (`sys_lseek`); aligned with `fs::SeekWhence`.
inline constexpr uint32_t SEEK_SET = 0;
inline constexpr uint32_t SEEK_CUR = 1;
inline constexpr uint32_t SEEK_END = 2;

// Qid type bits (`qid::type`); aligned with `fs::QidType`.
inline constexpr uint8_t QID_FILE = 0x00U;
inline constexpr uint8_t QID_STREAM = 0x10U;
inline constexpr uint8_t QID_EXCL = 0x20U;
inline constexpr uint8_t QID_APPEND = 0x40U;
inline constexpr uint8_t QID_DIR = 0x80U;

// Permission and node-type bits (`stat_info::mode`); aligned with `fs::Mode`.
inline constexpr uint32_t MODE_PERM_MASK = 0777U;
inline constexpr uint32_t MODE_DEFAULT_FILE = 0644U;
inline constexpr uint32_t MODE_DEFAULT_DIR = 0755U;
inline constexpr uint32_t MODE_EXCL = 0x20000000U;
inline constexpr uint32_t MODE_APPEND = 0x40000000U;
inline constexpr uint32_t MODE_DIR = 0x80000000U;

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
static_assert(std::is_standard_layout_v<wait_status>);
static_assert(std::has_unique_object_representations_v<wait_status>);

// Snapshot record for one registered process returned by `PROC_LIST`.
struct proc_info {
    uint64_t pid;
    uint32_t state;  // uapi::ProcState value
    uint32_t thread_count;
    char name[PROC_NAME_MAX];  // NUL-terminated
};

static_assert(sizeof(proc_info) == 40);
static_assert(std::is_standard_layout_v<proc_info>);
static_assert(std::has_unique_object_representations_v<proc_info>);

// Wire representation of a VFS node identity (`fs::qid`).
struct qid {
    uint64_t path;
    uint32_t version;
    uint8_t type;
    uint8_t _pad[3];
};

static_assert(sizeof(qid) == 16);
static_assert(std::is_standard_layout_v<qid>);
static_assert(std::has_unique_object_representations_v<qid>);

// File/directory metadata returned by `STAT`, `FSTAT`, and `READDIR`.
struct stat_info {
    qid id;
    uint32_t mode;
    uint32_t _pad;
    uint64_t length;
    uint64_t mtime;
    char name[NAME_MAX + 1];  // NUL-terminated
    uint8_t _pad2[7];
};

using dir_entry = stat_info;

static_assert(sizeof(stat_info) == 112);
static_assert(std::is_standard_layout_v<stat_info>);
static_assert(std::has_unique_object_representations_v<stat_info>);

// String slice passed in `spawn_opts::argv`.
struct str_slice {
    USER_PTR(const char) ptr;
    size_t len;
};

static_assert(sizeof(str_slice) == 16);
static_assert(std::is_standard_layout_v<str_slice>);
static_assert(std::has_unique_object_representations_v<str_slice>);

// Per-fd inheritance override entry for `SPAWN`.
struct spawn_fd_map {
    Fd child_fd;
    Fd parent_fd;  // INVALID_FD (-1) explicitly closes child_fd
};

static_assert(sizeof(spawn_fd_map) == 8);
static_assert(std::is_standard_layout_v<spawn_fd_map>);
static_assert(std::has_unique_object_representations_v<spawn_fd_map>);

// Optional argument and fd inheritance specification for `SPAWN`.
struct spawn_opts {
    USER_PTR(const str_slice) argv;
    size_t argc;
    USER_PTR(const spawn_fd_map) fd_map;
    size_t fd_map_count;
    USER_PTR(uint64_t) pid_out;
};

static_assert(sizeof(spawn_opts) == 40);
static_assert(std::is_standard_layout_v<spawn_opts>);
static_assert(std::has_unique_object_representations_v<spawn_opts>);

namespace err {

inline constexpr int64_t PERM = -1;          // EPERM: operation not permitted
inline constexpr int64_t NOENT = -2;         // ENOENT: no such file, directory, or program
inline constexpr int64_t SRCH = -3;          // ESRCH: no such process
inline constexpr int64_t INTR = -4;          // EINTR: interrupted system call
inline constexpr int64_t IO = -5;            // EIO: I/O error
inline constexpr int64_t TOOBIG = -7;        // E2BIG: argument list or bytes exceed limit
inline constexpr int64_t NOEXEC = -8;        // ENOEXEC: exec format error
inline constexpr int64_t BADF = -9;          // EBADF: invalid file descriptor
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
inline constexpr int64_t MFILE = -24;        // EMFILE: per-process fd table full
inline constexpr int64_t NOSPC = -28;        // ENOSPC: no space left on device
inline constexpr int64_t SPIPE = -29;        // ESPIPE: illegal seek or positional I/O on stream
inline constexpr int64_t ROFS = -30;         // EROFS: read-only filesystem
inline constexpr int64_t RANGE = -34;        // ERANGE: buffer too small
inline constexpr int64_t NAMETOOLONG = -36;  // ENAMETOOLONG: path or name too long
inline constexpr int64_t NOSYS = -38;        // ENOSYS: unimplemented syscall number
inline constexpr int64_t NOTEMPTY = -39;     // ENOTEMPTY: directory not empty
inline constexpr int64_t NOTSUP = -95;       // EOPNOTSUPP: operation not supported

}  // namespace err

}  // namespace uapi
