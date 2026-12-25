#include "proc/user_programs.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "dev/char_device.h"
#include "diag/console.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "proc/elf_loader.h"
#include "proc/fd_table.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "uapi/syscall.h"
#include "util/result.h"
#include "util/unique_ptr.h"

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

Result<Vaddr> setup_initial_user_stack(Paddr user_pt,
                                       std::span<const std::string_view> argv) noexcept {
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

    uint64_t table[uapi::MAX_ARGC + 2]{};
    table[0] = static_cast<uint64_t>(argv.size());

    uint64_t str_cursor = strings_base;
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

    if(!vm::copy_to_user(user_pt, vaddr(sp), table, table_bytes)) {
        return std::unexpected(uapi::err::FAULT);
    }
    return vaddr(sp);
}

Result<void> attach_console_stdio(FdTable& fds, const fs::Namespace& ns) noexcept {
    RefPtr<fs::OpenFile> stdin_file = SEELE_TRY(ns.open("/dev/console", fs::OpenMode::Read));
    RefPtr<fs::OpenFile> stdout_file = SEELE_TRY(ns.open("/dev/console", fs::OpenMode::Write));
    RefPtr<fs::OpenFile> stderr_file = SEELE_TRY(ns.open("/dev/console", fs::OpenMode::Write));

    if(!fds.insert_at(uapi::STDIN_FD, std::move(stdin_file)) ||
       !fds.insert_at(uapi::STDOUT_FD, std::move(stdout_file)) ||
       !fds.insert_at(uapi::STDERR_FD, std::move(stderr_file))) {
        return std::unexpected(uapi::err::MFILE);
    }
    return {};
}

Result<void> attach_console_stdio(Process& proc) noexcept {
    RefPtr<fs::Namespace> ns = proc.ns();
    if(!ns) {
        return std::unexpected(uapi::err::NOENT);
    }
    return attach_console_stdio(proc.fds(), *ns);
}

Result<elf::loaded_user_image> load_user_program(std::string_view name,
                                                 std::span<const std::string_view> argv) noexcept {
    const std::optional<std::span<const std::byte>> image = find_user_program(name);
    if(!image.has_value()) {
        return std::unexpected(uapi::err::NOENT);
    }

    std::optional<elf::loaded_user_image> loaded = elf::load_user_elf(*image);
    if(!loaded.has_value()) {
        return std::unexpected(uapi::err::NOMEM);
    }

    loaded->user_sp = SEELE_TRY(setup_initial_user_stack(loaded->pagetable.get(), argv));
    return std::move(*loaded);
}

Result<ProcessHandle> spawn_user_program(std::string_view name) noexcept {
    const std::string_view default_argv[1]{name};
    elf::loaded_user_image loaded = SEELE_TRY(load_user_program(name, std::span{default_argv}));

    RefPtr<fs::Namespace> ns = fs::root_namespace();
    RefPtr<fs::Chan> cwd = ns ? ns->root() : RefPtr<fs::Chan>{};

    UniquePtr<FdTable> fds = make_unique<FdTable>();
    if(dev::active_char() != nullptr) {
        if(!ns) {
            return std::unexpected(uapi::err::NOENT);
        }
        const Result<void> attached = attach_console_stdio(*fds, *ns);
        if(!attached.has_value()) {
            fds->clear();
            return std::unexpected(attached.error());
        }
    }

    ProcessHandle process = proc::create_process(std::move(loaded.pagetable),
                                                 name,
                                                 std::move(ns),
                                                 std::move(cwd),
                                                 std::move(fds));

    const std::optional<Tid> tid = process->spawn_user_thread(loaded.entry, loaded.user_sp);
    if(tid.has_value()) {
        LOG_INFO("proc: spawned user '{}' pid {} tid {} (entry {}, usp {})",
                 process->name(),
                 process->pid(),
                 *tid,
                 loaded.entry,
                 loaded.user_sp);
    }
    return process;
}

}  // namespace proc
