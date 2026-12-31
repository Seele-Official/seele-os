#pragma once

// User program creation, initial stack setup, and one-shot spawn helpers.
//
// `create_user_program()` materializes an unstarted user process in memory
// (`ProcessState::Created`): it loads ELF64 `PT_LOAD` segments via
// `proc/elf_loader`, maps a zeroed guarded initial user stack
// `[vm::u::STACK_BASE, vm::u::STACK_TOP)`, and calls `Process::create()` with
// the caller-supplied (or default) `FdTable` and `vfs_context`, returning
// `{process, entry}`. Because `ProcessManager` only registers a process on
// `Process::start()`, dropping an unstarted `ProcessHandle` automatically
// reclaims its address space, fds, and VFS references in
// `Process::on_zero_refs()`.
//
// Callers that need pre-start inspection or two-phase publication (such as
// `sys_spawn`) compose `create_user_program()`, `setup_initial_stack()`, and
// `Process::start()`. Callers that want load + stack setup + start in one step
// can use `spawn_user_program()`.

#include <span>
#include <string_view>

#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "proc/fd_table.h"
#include "proc/process.h"
#include "util/ref_ptr.h"
#include "util/result.h"
#include "util/unique_ptr.h"

namespace proc {

// Default 16-byte aligned initial user stack pointer for a freshly created
// process with no `argv` written. Because `create_user_program()` zero-fills
// `[vm::u::STACK_BASE, vm::u::STACK_TOP)`, `[INITIAL_USER_SP, vm::u::STACK_TOP)`
// already forms a valid RISC-V SysV empty frame `{argc = 0, argv[0] = nullptr}`.
inline constexpr Vaddr INITIAL_USER_SP = vm::u::STACK_TOP - 16;

// Unstarted user process image returned by `create_user_program()`.
struct user_program {
    ProcessHandle process{};
    Vaddr entry{};
};

// Extract a display/process name from `path` (`PathView{path}.filename()`,
// falling back to `path` when empty).
[[nodiscard]] std::string_view program_name_from_path(std::string_view path) noexcept;

// Build a fresh `FdTable` with `/dev/console` opened in `ns` onto fds 0
// (`Read`), 1 (`Write`), and 2 (`Write`). Precondition: `ns` is non-null.
// Opens all three handles before allocating the table.
[[nodiscard]] Result<UniquePtr<FdTable>>
    make_console_stdio_fds(RefPtr<fs::Namespace> ns = fs::root_namespace()) noexcept;

// Create an unstarted user process (`ProcessState::Created`) in memory from an
// open ELF64 executable `file`. Loads `PT_LOAD` segments via
// `elf::load_user_elf()`, maps the zeroed guarded user stack, and delegates to
// `Process::create()` with `name`, `fds`, and `vfs`. Preconditions: `fds`,
// `vfs.ns`, and `vfs.cwd` are non-null. Does not populate `argv` or start
// execution.
[[nodiscard]] Result<user_program>
    create_user_program(fs::OpenFile& file,
                        std::string_view name = "",
                        UniquePtr<FdTable> fds = make_unique<FdTable>(),
                        vfs_context vfs = root_vfs()) noexcept;

// Resolve and open `path` read-only via `vfs.ns->open(*vfs.cwd, path, Read)`
// and delegate to `create_user_program(fs::OpenFile&, ...)`. When `name` is
// empty, defaults the process name to `program_name_from_path(path)`.
// Preconditions: `fds`, `vfs.ns`, and `vfs.cwd` are non-null.
[[nodiscard]] Result<user_program>
    create_user_program(std::string_view path,
                        UniquePtr<FdTable> fds = make_unique<FdTable>(),
                        vfs_context vfs = root_vfs(),
                        std::string_view name = "") noexcept;

// Write the RISC-V SysV initial user stack frame
// `[argc, argv[0..argc-1], nullptr]` followed by NUL-terminated argument
// strings immediately below `vm::u::STACK_TOP` into an already-mapped
// `[vm::u::STACK_BASE, vm::u::STACK_TOP)` region of `user_pt`, returning the
// 16-byte aligned initial `sp`. Returns `TOOBIG` (without modifying user
// memory) if `argv` exceeds `uapi::MAX_ARGC` / `uapi::MAX_ARG_BYTES` or
// overflows the initial stack, or `FAULT` if writing to `user_pt` fails.
[[nodiscard]] Result<Vaddr> setup_initial_stack(Paddr user_pt,
                                                std::span<const std::string_view> argv) noexcept;

// Convenience overload populating `proc`'s mapped initial user stack.
[[nodiscard]] inline Result<Vaddr>
    setup_initial_stack(Process& proc, std::span<const std::string_view> argv) noexcept {
    return setup_initial_stack(proc.pagetable(), argv);
}

// Convenience wrapper over `create_user_program(file, ...)`,
// `setup_initial_stack()`, and `Process::start()`. When `argv` is empty, uses
// `INITIAL_USER_SP` (`argc = 0`). Returns the started `ProcessHandle`.
[[nodiscard]] Result<ProcessHandle>
    spawn_user_program(fs::OpenFile& file,
                       std::span<const std::string_view> argv = {},
                       std::string_view name = "",
                       UniquePtr<FdTable> fds = make_unique<FdTable>(),
                       vfs_context vfs = root_vfs()) noexcept;

// Convenience wrapper over `create_user_program(path, ...)`,
// `setup_initial_stack()`, and `Process::start()`. When `argv` is empty, uses
// `INITIAL_USER_SP` (`argc = 0`). When `name` is empty, defaults the process
// name to `program_name_from_path(path)`. Returns the started `ProcessHandle`.
[[nodiscard]] Result<ProcessHandle>
    spawn_user_program(std::string_view path,
                       std::span<const std::string_view> argv = {},
                       UniquePtr<FdTable> fds = make_unique<FdTable>(),
                       vfs_context vfs = root_vfs(),
                       std::string_view name = "") noexcept;

}  // namespace proc
