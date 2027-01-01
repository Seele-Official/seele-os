#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "arch/riscv.h"
#include "concurrency/intr_guard.h"
#include "diag/console.h"
#include "fs/types.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "proc/exec.h"
#include "proc/fd_table.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "proc/thread.h"
#include "sched/schedule.h"
#include "syscall/uaccess.h"
#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"
#include "util/ref_ptr.h"
#include "util/result.h"
#include "util/unique_ptr.h"

namespace {

constexpr size_t PROC_LIST_MAX = 64;

// Kernel-owned, validated copy of the optional `SPAWN` options. A null user
// `opts` pointer yields the default request (no explicit `argv`, no `fd_map`,
// no `pid_out`), so callers never branch on whether options were supplied.
struct spawn_request {
    UniquePtr<std::string_view[]> argv_views{};
    size_t argc = 0;
    UniquePtr<uapi::spawn_fd_map[]> fd_map{};
    size_t fd_map_count = 0;
    uapi::UserPtr<uint64_t> pid_out{};
    // Owns the staged argument strings referenced by `argv_views`.
    phymem::UniquePage arg_page{};

    [[nodiscard]] std::span<const std::string_view> argv_span() const noexcept {
        return {argv_views.get(), argc};
    }

    [[nodiscard]] std::span<const uapi::spawn_fd_map> fd_map_span() const noexcept {
        return {fd_map.get(), fd_map_count};
    }
};

// Copy `wire.argv` slices and their strings out of user space into heap-owned
// arrays and a dedicated 4 KiB staging page. On success, `request.argv_views`
// reference the staged NUL-terminated strings in `request.arg_page`.
[[nodiscard]] Result<void> stage_spawn_argv(Paddr pt,
                                            const uapi::spawn_opts& wire,
                                            spawn_request& request) noexcept {
    if(wire.argc == 0) {
        return {};
    }
    UniquePtr<uapi::str_slice[]> slices =
        SEELE_TRY(syscall::copy_user_struct(pt, wire.argv, wire.argc));

    size_t total_bytes = 0;
    for(size_t i = 0; i < wire.argc; ++i) {
        const uapi::str_slice& s = slices[i];
        if(s.len > 0 && !s.ptr) {
            return std::unexpected(uapi::err::FAULT);
        }
        if(s.len >= uapi::MAX_ARG_BYTES || total_bytes > uapi::MAX_ARG_BYTES - (s.len + 1)) {
            return std::unexpected(uapi::err::TOOBIG);
        }
        total_bytes += s.len + 1;
    }

    phymem::UniquePage page = phymem::alloc(riscv::PGSIZE);
    if(!page) {
        return std::unexpected(uapi::err::NOMEM);
    }
    UniquePtr<std::string_view[]> views = try_make_unique<std::string_view[]>(wire.argc);
    if(!views) {
        return std::unexpected(uapi::err::NOMEM);
    }
    char* const stage_buf = to_pointer<char>(vm::k::p2v(page.get()));

    size_t offset = 0;
    for(size_t i = 0; i < wire.argc; ++i) {
        const uapi::str_slice& s = slices[i];
        if(s.len > 0 &&
           !vm::copy_from_user(pt, stage_buf + offset, syscall::user_vaddr(s.ptr), s.len)) {
            return std::unexpected(uapi::err::FAULT);
        }
        stage_buf[offset + s.len] = '\0';
        views[i] = std::string_view{stage_buf + offset, s.len};
        offset += s.len + 1;
    }
    request.argv_views = std::move(views);
    request.argc = wire.argc;
    request.arg_page = std::move(page);
    return {};
}

// Validate and copy the optional `SPAWN` options out of user space. Returns a
// default request when `opts` is null.
[[nodiscard]] Result<spawn_request>
    parse_spawn_request(Paddr pt, uapi::UserPtr<const uapi::spawn_opts> opts) noexcept {
    spawn_request request{};
    if(!opts) {
        return request;
    }

    const uapi::spawn_opts wire = SEELE_TRY(syscall::copy_user_struct(pt, opts));
    if(wire.pid_out && !syscall::is_user_writable(pt, wire.pid_out, sizeof(uint64_t))) {
        return std::unexpected(uapi::err::FAULT);
    }
    if(wire.argc > uapi::MAX_ARGC) {
        return std::unexpected(uapi::err::TOOBIG);
    }
    if(wire.argc > 0 && !wire.argv) {
        return std::unexpected(uapi::err::FAULT);
    }
    if(wire.fd_map_count > proc::MAX_FD_MAP) {
        return std::unexpected(uapi::err::INVAL);
    }
    if(wire.fd_map_count > 0 && !wire.fd_map) {
        return std::unexpected(uapi::err::FAULT);
    }

    SEELE_TRY_VOID(stage_spawn_argv(pt, wire, request));
    if(wire.fd_map_count > 0) {
        request.fd_map = SEELE_TRY(syscall::copy_user_struct(pt, wire.fd_map, wire.fd_map_count));
        request.fd_map_count = wire.fd_map_count;
    }
    request.pid_out = wire.pid_out;
    return request;
}

}  // namespace

namespace uapi::abi {

extern "C" [[noreturn]] void sys_exit() noexcept {
    proc::Thread* const current = syscall::current_thread();
    LOG_DEBUG("syscall: user thread tid {} (pid {}) exited",
              current->tid(),
              current->process().pid());

    proc::exit_current_thread();
}

extern "C" [[noreturn]] void sys_exit_group(int64_t status) noexcept {
    proc::Thread* const current = syscall::current_thread();
    LOG_DEBUG("syscall: user process pid {} exited with status {}",
              current->process().pid(),
              status);

    proc::exit_current_process(status);
}

extern "C" void sys_sched_yield() noexcept {
    IntrGuard guard{};
    sched::yield();
}

extern "C" uint64_t sys_getpid() noexcept {
    return syscall::current_process().pid();
}

extern "C" uint64_t sys_gettid() noexcept {
    return syscall::current_thread()->tid();
}

extern "C" int64_t sys_spawn(uapi::UserPtr<const char> path,
                             size_t path_len,
                             uapi::UserPtr<const uapi::spawn_opts> opts) noexcept {
    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    const fs::PathBuf path_buf = SEELE_TRY_ERRNO(syscall::copy_user_path(pt, path, path_len));
    const std::string_view path_sv = path_buf.view();

    proc::vfs_context parent_vfs = current_proc.vfs();
    if(!parent_vfs.ns || !parent_vfs.cwd) {
        return uapi::err::NOENT;
    }

    spawn_request request = SEELE_TRY_ERRNO(parse_spawn_request(pt, opts));

    // Clone the child's inherited FdTable first so invalid `fd_map` entries
    // fail fast before opening or loading the executable.
    UniquePtr<proc::FdTable> child_fds =
        SEELE_TRY_ERRNO(current_proc.fds().clone(request.fd_map_span()));

    // Reserve the parent fd before starting the child so a full table fails
    // without leaving a started process behind.
    std::optional<proc::ReservedFd> child_reservation = current_proc.fds().reserve();
    if(!child_reservation.has_value()) {
        return uapi::err::MFILE;
    }

    // Default `argv` to `{path}` when the request has no explicit arguments.
    const std::string_view default_argv[1]{path_sv};
    const std::span<const std::string_view> argv =
        request.argc == 0 ? std::span<const std::string_view>{default_argv} : request.argv_span();

    proc::ProcessHandle child = SEELE_TRY_ERRNO(
        proc::spawn_user_program(path_sv, argv, std::move(child_fds), std::move(parent_vfs)));
    const uint64_t child_pid = child->pid();

    if(request.pid_out) {
        const Result<void> published = syscall::copy_to_user_struct(pt, request.pid_out, child_pid);
        if(!published.has_value()) {
            child->terminate(-1);
            return published.error();
        }
    }

    const std::string_view child_name = child->name();
    const uapi::Fd child_fd = child_reservation->insert(std::move(child));

    LOG_DEBUG("syscall: pid {} spawned '{}' pid {} as fd {}",
              current_proc.pid(),
              child_name,
              child_pid,
              child_fd);
    return static_cast<int64_t>(child_fd);
}

extern "C" int64_t sys_open_process(uint64_t pid) noexcept {
    if(pid == proc::KERNEL_PID) {
        return uapi::err::PERM;
    }

    proc::ProcessHandle target = proc::find(pid);
    if(!target) {
        return uapi::err::SRCH;
    }

    const std::optional<uapi::Fd> fd = syscall::current_process().fds().insert(std::move(target));
    if(!fd.has_value()) {
        return uapi::err::MFILE;
    }
    return static_cast<int64_t>(*fd);
}

extern "C" int64_t sys_wait(uapi::Fd fd, uapi::UserPtr<uapi::wait_status> status) noexcept {
    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    if(status && !vm::u::is_mapped(pt,
                                   syscall::user_vaddr(status),
                                   sizeof(uapi::wait_status),
                                   riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    proc::ProcessHandle target = current_proc.fds().get<proc::ProcessHandle>(fd);
    if(!target) {
        return uapi::err::BADF;
    }
    if(target.get() == &current_proc) {
        return uapi::err::INVAL;
    }

    const std::optional<proc::exit_status> st = target->wait_interruptible();
    if(!st.has_value()) {
        return uapi::err::INTR;
    }
    if(status) {
        uapi::wait_status out{
            .code = st->code,
            .fault_cause = st->fault_cause,
        };
        SEELE_TRY_VOID_ERRNO(syscall::copy_to_user_struct(pt, status, out));
    }
    return 0;
}

extern "C" int64_t sys_kill(uapi::Fd fd, int64_t exit_code) noexcept {
    proc::ProcessHandle target = syscall::current_process().fds().get<proc::ProcessHandle>(fd);
    if(!target) {
        return uapi::err::BADF;
    }
    target->terminate(exit_code);
    return 0;
}

extern "C" int64_t sys_thread_create(uintptr_t entry_addr,
                                     uintptr_t user_sp_addr,
                                     uint64_t arg) noexcept {
    if((entry_addr & 1ull) != 0 || user_sp_addr < 16 || (user_sp_addr % 16) != 0) {
        return uapi::err::INVAL;
    }

    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();
    const Vaddr entry_va = vaddr(entry_addr);
    const Vaddr stack_va = vaddr(user_sp_addr);

    if(!vm::u::translate(pt, entry_va, riscv::PTE_R | riscv::PTE_X).has_value()) {
        return uapi::err::FAULT;
    }
    if(!vm::u::is_mapped(pt, stack_va - 16, 16, riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    const std::optional<proc::Tid> tid = current_proc.spawn_user_thread(entry_va, stack_va, arg);
    if(!tid.has_value()) {
        return uapi::err::INVAL;
    }
    return static_cast<int64_t>(*tid);
}

extern "C" int64_t sys_proc_list(uapi::UserPtr<uapi::proc_info> buf, size_t capacity) noexcept {
    if(capacity == 0) {
        return static_cast<int64_t>(proc::process_count());
    }

    const size_t cap = (capacity > PROC_LIST_MAX) ? PROC_LIST_MAX : capacity;
    const size_t bytes = cap * sizeof(uapi::proc_info);
    const Paddr pt = syscall::current_pagetable();
    const Vaddr buf_va = syscall::user_vaddr(buf);
    if(!vm::u::is_mapped(pt, buf_va, bytes, riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    uapi::proc_info stage[PROC_LIST_MAX]{};
    const size_t count = proc::snapshot_processes(std::span<uapi::proc_info>{stage, cap});
    if(count > 0 && !vm::copy_to_user(pt, buf_va, stage, count * sizeof(uapi::proc_info))) {
        return uapi::err::FAULT;
    }
    return static_cast<int64_t>(count);
}

}  // namespace uapi::abi
