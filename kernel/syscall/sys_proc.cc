#include <array>
#include <cstddef>
#include <cstdint>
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

    fs::PathBuf path_buf{};
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, path, path_len, path_buf));
    const std::string_view path_sv = path_buf.view();

    proc::vfs_context parent_vfs = current_proc.vfs();
    if(!parent_vfs.ns || !parent_vfs.cwd) {
        return uapi::err::NOENT;
    }

    const bool has_opts = static_cast<bool>(opts);
    uapi::spawn_opts parsed_opts{};
    if(has_opts) {
        parsed_opts = SEELE_TRY_ERRNO(syscall::copy_user_struct(pt, opts));
        if(parsed_opts.pid_out && !vm::u::is_mapped(pt,
                                                    syscall::user_vaddr(parsed_opts.pid_out),
                                                    sizeof(uint64_t),
                                                    riscv::PTE_R | riscv::PTE_W)) {
            return uapi::err::FAULT;
        }
        if(parsed_opts.argc > uapi::MAX_ARGC) {
            return uapi::err::TOOBIG;
        }
        if(parsed_opts.argc > 0 && !parsed_opts.argv) {
            return uapi::err::FAULT;
        }
        if(parsed_opts.fd_map_count > proc::MAX_FD_MAP) {
            return uapi::err::INVAL;
        }
        if(parsed_opts.fd_map_count > 0 && !parsed_opts.fd_map) {
            return uapi::err::FAULT;
        }
    }

    // Stage argv strings in a dedicated 4 KiB page rather than on the 16 KiB
    // kernel stack. Default `argv` to `{path_sv}` when `argc == 0`.
    phymem::UniquePage arg_page{};
    std::array<std::string_view, uapi::MAX_ARGC> argv_views{};
    const std::string_view default_argv[1]{path_sv};
    std::span<const std::string_view> argv_span{default_argv};

    if(has_opts && parsed_opts.argc > 0) {
        uapi::str_slice slices[uapi::MAX_ARGC]{};
        if(!vm::copy_from_user(pt,
                               slices,
                               syscall::user_vaddr(parsed_opts.argv),
                               parsed_opts.argc * sizeof(uapi::str_slice))) {
            return uapi::err::FAULT;
        }

        size_t total_bytes = 0;
        for(size_t i = 0; i < parsed_opts.argc; ++i) {
            const uapi::str_slice& s = slices[i];
            if(s.len > 0 && !s.ptr) {
                return uapi::err::FAULT;
            }
            if(s.len >= uapi::MAX_ARG_BYTES || total_bytes > uapi::MAX_ARG_BYTES - (s.len + 1)) {
                return uapi::err::TOOBIG;
            }
            total_bytes += s.len + 1;
        }

        arg_page = phymem::alloc(riscv::PGSIZE);
        if(!arg_page) {
            return uapi::err::NOMEM;
        }
        char* const stage_buf = to_pointer<char>(vm::k::p2v(arg_page.get()));

        size_t offset = 0;
        for(size_t i = 0; i < parsed_opts.argc; ++i) {
            const uapi::str_slice& s = slices[i];
            if(s.len > 0 &&
               !vm::copy_from_user(pt, stage_buf + offset, syscall::user_vaddr(s.ptr), s.len)) {
                return uapi::err::FAULT;
            }
            stage_buf[offset + s.len] = '\0';
            argv_views[i] = std::string_view{stage_buf + offset, s.len};
            offset += s.len + 1;
        }
        argv_span = std::span<const std::string_view>{argv_views.data(), parsed_opts.argc};
    }

    // Copy fd_map from user space before creating the child process.
    uapi::spawn_fd_map fd_map_buf[proc::MAX_FD_MAP]{};
    size_t fd_map_count = 0;
    if(has_opts && parsed_opts.fd_map_count > 0) {
        fd_map_count = parsed_opts.fd_map_count;
        if(!vm::copy_from_user(pt,
                               fd_map_buf,
                               syscall::user_vaddr(parsed_opts.fd_map),
                               fd_map_count * sizeof(uapi::spawn_fd_map))) {
            return uapi::err::FAULT;
        }
    }

    // Clone the child's inherited FdTable first so invalid `fd_map` entries
    // fail fast before opening or loading the executable.
    UniquePtr<proc::FdTable> child_fds = SEELE_TRY_ERRNO(
        current_proc.fds().clone(std::span<const uapi::spawn_fd_map>{fd_map_buf, fd_map_count}));
    proc::user_program child = SEELE_TRY_ERRNO(
        proc::create_user_program(path_sv, std::move(child_fds), std::move(parent_vfs)));
    const Vaddr user_sp = SEELE_TRY_ERRNO(proc::setup_initial_stack(*child.process, argv_span));

    const uint64_t child_pid = child.process->pid();
    const std::optional<uapi::Fd> child_fd =
        current_proc.fds().insert(proc::ProcessHandle{child.process});
    if(!child_fd.has_value()) {
        return uapi::err::MFILE;
    }

    if(has_opts && parsed_opts.pid_out) {
        if(!vm::copy_to_user(pt,
                             syscall::user_vaddr(parsed_opts.pid_out),
                             &child_pid,
                             sizeof(child_pid))) {
            (void)current_proc.fds().close(*child_fd);
            child.process->terminate(-1);
            return uapi::err::FAULT;
        }
    }

    const proc::Tid tid = child.process->start(child.entry, user_sp);
    LOG_DEBUG("syscall: pid {} spawned '{}' pid {} tid {} as fd {}",
              current_proc.pid(),
              child.process->name(),
              child_pid,
              tid,
              *child_fd);
    return static_cast<int64_t>(*child_fd);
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
        uapi::wait_status out{};
        out.code = st->code;
        out.fault_cause = st->fault_cause;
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
