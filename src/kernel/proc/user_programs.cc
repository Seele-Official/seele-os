#include "proc/user_programs.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "diag/console.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "proc/elf_loader.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "uapi/syscall.h"

namespace proc {
namespace {

alignas(8) constexpr unsigned char g_shell_elf_bytes[] = {
#embed "shell.stripped.elf"
};

alignas(8) constexpr unsigned char g_ps_elf_bytes[] = {
#embed "ps.stripped.elf"
};

alignas(8) constexpr unsigned char g_mtdemo_elf_bytes[] = {
#embed "mtdemo.stripped.elf"
};

alignas(8) constexpr unsigned char g_spin_elf_bytes[] = {
#embed "spin.stripped.elf"
};

const user_program_entry g_programs[] = {
    {"shell",  std::as_bytes(std::span{g_shell_elf_bytes}) },
    {"ps",     std::as_bytes(std::span{g_ps_elf_bytes})    },
    {"mtdemo", std::as_bytes(std::span{g_mtdemo_elf_bytes})},
    {"spin",   std::as_bytes(std::span{g_spin_elf_bytes})  },
};

}  // namespace

std::span<const user_program_entry> user_programs() noexcept {
    return std::span<const user_program_entry>{g_programs};
}

std::optional<std::span<const std::byte>> find_user_program(std::string_view name) noexcept {
    for(const user_program_entry& entry: g_programs) {
        if(entry.name == name) {
            return entry.image;
        }
    }
    return std::nullopt;
}

std::expected<loaded_user_program, int64_t> load_user_program(std::string_view name) noexcept {
    const std::optional<std::span<const std::byte>> image = find_user_program(name);
    if(!image.has_value()) {
        return std::unexpected(uapi::err::NOENT);
    }

    const Paddr user_pt = vm::create_process_pagetable();
    const std::optional<elf::loaded_user_image> loaded = elf::load_user_elf(user_pt, *image);
    if(!loaded.has_value()) {
        phymem::free(user_pt);
        return std::unexpected(uapi::err::NOMEM);
    }

    ProcessHandle process = proc::create_process(user_pt, name);
    return loaded_user_program{std::move(process), *loaded};
}

std::expected<ProcessHandle, int64_t> spawn_user_program(std::string_view name) noexcept {
    std::expected<loaded_user_program, int64_t> loaded = load_user_program(name);
    if(!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }

    ProcessHandle process = std::move(loaded->process);
    const std::optional<Tid> tid =
        process->spawn_user_thread(loaded->image.entry, loaded->image.user_sp);
    if(tid.has_value()) {
        LOG_INFO("proc: spawned user '{}' pid {} tid {} (entry {:#018x}, usp {:#018x})",
                 process->name(),
                 process->pid(),
                 *tid,
                 to_uint64(loaded->image.entry),
                 to_uint64(loaded->image.user_sp));
    }
    return process;
}

}  // namespace proc
