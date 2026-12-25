#pragma once

// Registry and loader for embedded user-mode ELF64 executables.
//
// Each built-in user executable (`shell`, `ps`, `mtdemo`, `spin`) is built as a
// standalone RISC-V ELF64 image under `src/user/`, stripped, and embedded into
// the kernel via C++26 `#embed`. `load_user_program()` loads the ELF image and
// populates its initial user stack without creating a `Process`;
// `spawn_user_program()` prepares all resources, creates/registers the process
// in one step, and immediately starts it.

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include "fs/namespace.h"
#include "mm/addr.h"
#include "proc/elf_loader.h"
#include "proc/fd_table.h"
#include "proc/process.h"
#include "util/result.h"

namespace proc {

struct user_program_entry {
    std::string_view name;
    std::span<const std::byte> image;
};

// All embedded stripped ELF64 user programs.
[[nodiscard]] std::span<const user_program_entry> user_programs() noexcept;

// Look up an embedded user ELF64 image by program name.
[[nodiscard]] std::optional<std::span<const std::byte>>
    find_user_program(std::string_view name) noexcept;

// Populate the initial RISC-V SysV user stack layout
// `[argc, argv[0..argc-1], nullptr]` followed by NUL-terminated argument
// strings below `vm::u::STACK_TOP` inside `user_pt`, returning the 16-byte
// aligned initial `sp`. Returns `TOOBIG` if `argv` exceeds `MAX_ARGC` /
// `MAX_ARG_BYTES` or `FAULT` if writing to `user_pt` fails.
[[nodiscard]] Result<Vaddr>
    setup_initial_user_stack(Paddr user_pt, std::span<const std::string_view> argv) noexcept;

// Open `/dev/console` in `ns` onto fds 0 (`Read`), 1 (`Write`), and 2 (`Write`)
// in `fds`. All three opens must succeed before inserting into `fds`,
// so `fds` remains untouched on error.
[[nodiscard]] Result<void> attach_console_stdio(FdTable& fds, const fs::Namespace& ns) noexcept;

// Open `/dev/console` in `proc.ns()` onto fds 0 (`Read`), 1 (`Write`), and 2
// (`Write`).
[[nodiscard]] Result<void> attach_console_stdio(Process& proc) noexcept;

// Load embedded user program `name` into a fresh private page table and
// populate its initial guarded user stack with `argv`. Returns negative
// `uapi::err::*` (`NOENT` if unknown, `NOMEM` on load failure, `TOOBIG`/`FAULT`
// on stack setup failure).
[[nodiscard]] Result<elf::loaded_user_image>
    load_user_program(std::string_view name, std::span<const std::string_view> argv) noexcept;

// Load embedded user program `name`, build its default `argc = 1` stack
// (`{name, nullptr}`), attach `/dev/console` stdio when `dev::active_char()`
// is present, create and register the process in a single step, and enqueue its
// initial U-mode thread on the current hart. Dropping the returned
// `ProcessHandle` lets the process run detached and auto-reclaim on exit.
// Returns negative `uapi::err::*` on failure.
[[nodiscard]] Result<ProcessHandle> spawn_user_program(std::string_view name) noexcept;

}  // namespace proc
