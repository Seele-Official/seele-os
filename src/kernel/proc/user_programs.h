#pragma once

// Registry and loader for embedded user-mode ELF64 executables.
//
// Each built-in user executable (`shell`, `ps`, `mtdemo`, `spin`) is built as a
// standalone RISC-V ELF64 image under `src/user/`, stripped, and embedded into
// the kernel via C++26 `#embed`. `load_user_program()` prepares an unstarted
// process so callers (such as `sys_spawn`) can install its handle before its
// initial thread runs; `spawn_user_program()` loads and immediately starts it.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "proc/elf_loader.h"
#include "proc/process.h"

namespace proc {

struct user_program_entry {
    std::string_view name;
    std::span<const std::byte> image;
};

struct loaded_user_program {
    ProcessHandle process;
    elf::loaded_user_image image;
};

// All embedded stripped ELF64 user programs.
[[nodiscard]] std::span<const user_program_entry> user_programs() noexcept;

// Look up an embedded user ELF64 image by program name.
[[nodiscard]] std::optional<std::span<const std::byte>>
    find_user_program(std::string_view name) noexcept;

// Create a fresh user `Process` named `name` and load its embedded ELF64 image
// and initial guarded stack without starting a thread yet. Returns negative
// `uapi::err::*` (`NOENT` if unknown, `NOMEM` on load failure).
[[nodiscard]] std::expected<loaded_user_program, int64_t>
    load_user_program(std::string_view name) noexcept;

// Load embedded user program `name` and enqueue its initial U-mode thread on
// the current hart. Dropping the returned `ProcessHandle` lets the process run
// detached and auto-reclaim on exit. Returns negative `uapi::err::*` on failure.
[[nodiscard]] std::expected<ProcessHandle, int64_t>
    spawn_user_program(std::string_view name) noexcept;

}  // namespace proc
