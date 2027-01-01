#include "proc/exec.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <utility>
#include <string.h>

#include "arch/riscv.h"
#include "dev/char_registry.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "proc/elf_loader.h"
#include "proc/fd_table.h"
#include "proc/process.h"
#include "uapi/syscall.h"
#include "util/path.h"
#include "util/ref_ptr.h"
#include "util/result.h"
#include "util/unique_ptr.h"

namespace proc {

static_assert(to_uint64(INITIAL_USER_SP) % 16 == 0,
              "proc::INITIAL_USER_SP must be 16-byte aligned");
static_assert(range_contains(vm::u::STACK_BASE, vm::u::STACK_TOP, INITIAL_USER_SP),
              "proc::INITIAL_USER_SP must lie inside [vm::u::STACK_BASE, vm::u::STACK_TOP)");

namespace {

struct stack_layout {
    uint64_t strings_base = 0;
    uint64_t sp = 0;
    size_t table_bytes = 0;
};

[[nodiscard]] Result<stack_layout>
    plan_initial_user_stack(std::span<const std::string_view> argv) noexcept {
    if(argv.size() > uapi::MAX_ARGC) {
        return std::unexpected(uapi::err::TOOBIG);
    }

    size_t str_bytes = 0;
    for(const std::string_view arg: argv) {
        if(arg.size() >= uapi::MAX_ARG_BYTES ||
           str_bytes > uapi::MAX_ARG_BYTES - (arg.size() + 1)) {
            return std::unexpected(uapi::err::TOOBIG);
        }
        str_bytes += arg.size() + 1;
    }

    const uint64_t top = to_uint64(vm::u::STACK_TOP);
    const uint64_t strings_base = top - str_bytes;
    const size_t ptr_slots = 1 + argv.size() + 1;
    const size_t table_bytes = ptr_slots * sizeof(uint64_t);
    const uint64_t raw_sp = strings_base - table_bytes;
    const uint64_t sp = raw_sp & ~uint64_t{15};
    if(sp < to_uint64(vm::u::STACK_BASE)) {
        return std::unexpected(uapi::err::TOOBIG);
    }

    return stack_layout{
        .strings_base = strings_base,
        .sp = sp,
        .table_bytes = table_bytes,
    };
}

[[nodiscard]] Result<void> map_initial_user_stack(Paddr user_pt) noexcept {
    for(Vaddr page_va = vm::u::STACK_BASE; page_va < vm::u::STACK_TOP; page_va += riscv::PGSIZE) {
        phymem::UniquePage page = phymem::alloc();
        if(!page) {
            LOG_ERR("proc: out of memory allocating user stack page");
            return std::unexpected(uapi::err::NOMEM);
        }
        memset(to_pointer<void>(vm::k::p2v(page.get())), 0, riscv::PGSIZE);
        if(!vm::u::map(user_pt, page_va, std::move(page), riscv::PTE_R | riscv::PTE_W)) {
            LOG_ERR("proc: out of memory mapping user stack page");
            return std::unexpected(uapi::err::NOMEM);
        }
    }
    return {};
}

}  // namespace

std::string_view program_name_from_path(std::string_view path) noexcept {
    const std::string_view name = PathView{path}.filename();
    return name.empty() ? path : name;
}

Result<UniquePtr<FdTable>> make_console_stdio_fds(RefPtr<fs::Namespace> ns) noexcept {
    SEELE_ASSERT(static_cast<bool>(ns),
                 "proc: make_console_stdio_fds() requires a non-null Namespace");
    if(dev::active_char() == nullptr) {
        return std::unexpected(uapi::err::NODEV);
    }
    static_assert(FdTable::is_valid_fd(uapi::STDIN_FD) && FdTable::is_valid_fd(uapi::STDOUT_FD) &&
                  FdTable::is_valid_fd(uapi::STDERR_FD));

    RefPtr<fs::OpenFile> stdin_file = SEELE_TRY(ns->open("/dev/console", fs::OpenMode::Read));
    RefPtr<fs::OpenFile> stdout_file = SEELE_TRY(ns->open("/dev/console", fs::OpenMode::Write));
    RefPtr<fs::OpenFile> stderr_file = SEELE_TRY(ns->open("/dev/console", fs::OpenMode::Write));

    UniquePtr<FdTable> fds = make_unique<FdTable>();
    SEELE_ASSERT(fds->insert_at(uapi::STDIN_FD, std::move(stdin_file)),
                 "proc: failed to install stdin fd");
    SEELE_ASSERT(fds->insert_at(uapi::STDOUT_FD, std::move(stdout_file)),
                 "proc: failed to install stdout fd");
    SEELE_ASSERT(fds->insert_at(uapi::STDERR_FD, std::move(stderr_file)),
                 "proc: failed to install stderr fd");
    return fds;
}

Result<user_program> create_user_program(fs::OpenFile& file,
                                         std::string_view name,
                                         UniquePtr<FdTable> fds,
                                         vfs_context vfs) noexcept {
    SEELE_ASSERT(static_cast<bool>(fds), "proc: create_user_program() requires a non-null FdTable");
    SEELE_ASSERT(static_cast<bool>(vfs.ns) && static_cast<bool>(vfs.cwd),
                 "proc: create_user_program() requires non-null VFS ns and cwd");

    elf::loaded_elf loaded = SEELE_TRY(elf::load_user_elf(file));
    SEELE_TRY_VOID(map_initial_user_stack(loaded.pagetable.get()));

    ProcessHandle process =
        Process::create(std::move(loaded.pagetable), name, std::move(fds), std::move(vfs));
    return user_program{
        .process = std::move(process),
        .entry = loaded.entry,
    };
}

Result<user_program> create_user_program(std::string_view path,
                                         UniquePtr<FdTable> fds,
                                         vfs_context vfs,
                                         std::string_view name) noexcept {
    SEELE_ASSERT(static_cast<bool>(fds), "proc: create_user_program() requires a non-null FdTable");
    SEELE_ASSERT(static_cast<bool>(vfs.ns) && static_cast<bool>(vfs.cwd),
                 "proc: create_user_program() requires non-null VFS ns and cwd");
    if(path.empty()) {
        return std::unexpected(uapi::err::INVAL);
    }

    RefPtr<fs::OpenFile> file = SEELE_TRY(vfs.ns->open(*vfs.cwd, path, fs::OpenMode::Read));
    const std::string_view proc_name = name.empty() ? program_name_from_path(path) : name;
    return create_user_program(*file, proc_name, std::move(fds), std::move(vfs));
}

namespace {

[[nodiscard]] Result<Vaddr> setup_initial_stack(Process& proc,
                                                std::span<const std::string_view> argv) noexcept {
    const Paddr user_pt = proc.pagetable();
    const stack_layout layout = SEELE_TRY(plan_initial_user_stack(argv));

    uint64_t table[uapi::MAX_ARGC + 2]{};
    table[0] = static_cast<uint64_t>(argv.size());

    uint64_t str_cursor = layout.strings_base;
    constexpr char NUL = '\0';
    for(size_t i = 0; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        table[1 + i] = str_cursor;
        if(!arg.empty() && !vm::copy_to_user(user_pt, vaddr(str_cursor), arg.data(), arg.size())) {
            return std::unexpected(uapi::err::FAULT);
        }
        if(!vm::copy_to_user(user_pt, vaddr(str_cursor + arg.size()), &NUL, 1)) {
            return std::unexpected(uapi::err::FAULT);
        }
        str_cursor += arg.size() + 1;
    }
    table[1 + argv.size()] = 0;

    if(!vm::copy_to_user(user_pt, vaddr(layout.sp), table, layout.table_bytes)) {
        return std::unexpected(uapi::err::FAULT);
    }
    return vaddr(layout.sp);
}

}  // namespace

[[nodiscard]] Result<ProcessHandle>
    spawn_user_program(user_program prog, std::span<const std::string_view> argv) noexcept {
    const Vaddr user_sp =
        argv.empty() ? INITIAL_USER_SP : SEELE_TRY(setup_initial_stack(*prog.process, argv));
    (void)prog.process->start(prog.entry, user_sp);
    return std::move(prog.process);
}

Result<ProcessHandle> spawn_user_program(fs::OpenFile& file,
                                         std::span<const std::string_view> argv,
                                         std::string_view name,
                                         UniquePtr<FdTable> fds,
                                         vfs_context vfs) noexcept {
    return spawn_user_program(
        SEELE_TRY(create_user_program(file, name, std::move(fds), std::move(vfs))),
        argv);
}

Result<ProcessHandle> spawn_user_program(std::string_view path,
                                         std::span<const std::string_view> argv,
                                         UniquePtr<FdTable> fds,
                                         vfs_context vfs,
                                         std::string_view name) noexcept {
    return spawn_user_program(
        SEELE_TRY(create_user_program(path, std::move(fds), std::move(vfs), name)),
        argv);
}

}  // namespace proc
