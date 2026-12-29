#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <string.h>

#include "arch/riscv.h"
#include "fs/chan.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "proc/process.h"
#include "syscall/uaccess.h"
#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"
#include "util/path.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace {

constexpr size_t READDIR_STAGE_ENTRIES = 4;

[[nodiscard]] uapi::stat_info to_uapi_stat(const fs::stat_info& src) noexcept {
    uapi::stat_info dst{};
    dst.id.path = src.id.path;
    dst.id.version = src.id.version;
    dst.id.type = static_cast<uint8_t>(src.id.type);
    dst.mode = static_cast<uint32_t>(src.mode);
    dst.length = src.length;
    dst.mtime = src.mtime;
    const std::string_view name = src.name.view();
    const size_t copy_len = std::min(name.size(), uapi::NAME_MAX);
    if(copy_len > 0) {
        memcpy(dst.name, name.data(), copy_len);
    }
    dst.name[copy_len] = '\0';
    return dst;
}

}  // namespace

namespace uapi::abi {

extern "C" int64_t sys_open(uapi::UserPtr<const char> path,
                            size_t path_len,
                            uint32_t flags,
                            uint32_t mode) noexcept {
    constexpr uint32_t VALID_FLAGS = uapi::O_ACCMODE | uapi::O_TRUNC | uapi::O_APPEND |
                                     uapi::O_RMCLOSE | uapi::O_CREAT | uapi::O_EXCL;
    if((flags & ~VALID_FLAGS) != 0U) {
        return uapi::err::INVAL;
    }
    const uint32_t acc = flags & uapi::O_ACCMODE;
    if(acc == uapi::O_ACCMODE) {
        return uapi::err::INVAL;
    }
    if(acc == uapi::O_RDONLY && (flags & uapi::O_TRUNC) != 0U) {
        return uapi::err::INVAL;
    }

    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    fs::PathBuf path_buf{};
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, path, path_len, path_buf));

    const proc::Process::vfs_context ctx = current_proc.vfs();
    if(!ctx.ns || !ctx.cwd) {
        return uapi::err::NOENT;
    }

    const fs::OpenMode open_mode =
        static_cast<fs::OpenMode>(flags & ~(uapi::O_CREAT | uapi::O_EXCL));
    const fs::Mode perm = static_cast<fs::Mode>(mode & uapi::MODE_PERM_MASK);

    RefPtr<fs::OpenFile> file{};
    if((flags & uapi::O_CREAT) == 0U) {
        file = SEELE_TRY_ERRNO(ctx.ns->open(*ctx.cwd, path_buf.view(), open_mode));
    } else if((flags & uapi::O_EXCL) != 0U) {
        file = SEELE_TRY_ERRNO(ctx.ns->create(*ctx.cwd, path_buf.view(), open_mode, perm));
    } else {
        for(int attempt = 0; attempt < 32; ++attempt) {
            Result<RefPtr<fs::OpenFile>> opened =
                ctx.ns->open(*ctx.cwd, path_buf.view(), open_mode);
            if(opened.has_value()) {
                file = std::move(*opened);
                break;
            }
            if(opened.error() != uapi::err::NOENT) {
                return opened.error();
            }
            Result<RefPtr<fs::OpenFile>> created =
                ctx.ns->create(*ctx.cwd, path_buf.view(), open_mode, perm);
            if(created.has_value()) {
                file = std::move(*created);
                break;
            }
            if(created.error() != uapi::err::EXIST) {
                return created.error();
            }
        }
        if(!file) {
            return uapi::err::EXIST;
        }
    }

    const std::optional<uapi::Fd> fd = current_proc.fds().insert(std::move(file));
    if(!fd.has_value()) {
        return uapi::err::MFILE;
    }
    return static_cast<int64_t>(*fd);
}

extern "C" int64_t sys_mkdir(uapi::UserPtr<const char> path,
                             size_t path_len,
                             uint32_t mode) noexcept {
    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    fs::PathBuf path_buf{};
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, path, path_len, path_buf));

    const proc::Process::vfs_context ctx = current_proc.vfs();
    if(!ctx.ns || !ctx.cwd) {
        return uapi::err::NOENT;
    }

    const fs::Mode perm = static_cast<fs::Mode>(mode & uapi::MODE_PERM_MASK);
    return to_errno(ctx.ns->mkdir(*ctx.cwd, path_buf.view(), perm));
}

extern "C" int64_t sys_stat(uapi::UserPtr<const char> path,
                            size_t path_len,
                            uapi::UserPtr<uapi::stat_info> out) noexcept {
    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    fs::PathBuf path_buf{};
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, path, path_len, path_buf));

    if(!out || !vm::u::is_mapped(pt,
                                 syscall::user_vaddr(out),
                                 sizeof(uapi::stat_info),
                                 riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    const proc::Process::vfs_context ctx = current_proc.vfs();
    if(!ctx.ns || !ctx.cwd) {
        return uapi::err::NOENT;
    }

    const fs::stat_info info = SEELE_TRY_ERRNO(ctx.ns->stat(*ctx.cwd, path_buf.view()));
    const uapi::stat_info wire = to_uapi_stat(info);
    SEELE_TRY_VOID_ERRNO(syscall::copy_to_user_struct(pt, out, wire));
    return 0;
}

extern "C" int64_t sys_fstat(uapi::Fd fd, uapi::UserPtr<uapi::stat_info> out) noexcept {
    proc::Process& current_proc = syscall::current_process();
    RefPtr<fs::OpenFile> file = current_proc.fds().get<RefPtr<fs::OpenFile>>(fd);
    if(!file) {
        return uapi::err::BADF;
    }

    const Paddr pt = current_proc.pagetable();
    if(!out || !vm::u::is_mapped(pt,
                                 syscall::user_vaddr(out),
                                 sizeof(uapi::stat_info),
                                 riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    const fs::stat_info info = SEELE_TRY_ERRNO(file->stat());
    const uapi::stat_info wire = to_uapi_stat(info);
    SEELE_TRY_VOID_ERRNO(syscall::copy_to_user_struct(pt, out, wire));
    return 0;
}

extern "C" int64_t sys_readdir(uapi::Fd fd,
                               uapi::UserPtr<uapi::dir_entry> buf,
                               size_t capacity) noexcept {
    proc::Process& current_proc = syscall::current_process();
    RefPtr<fs::OpenFile> file = current_proc.fds().get<RefPtr<fs::OpenFile>>(fd);
    if(!file || !fs::can_read(file->mode())) {
        return uapi::err::BADF;
    }
    if(!fs::is_dir(file->qid_info())) {
        return uapi::err::NOTDIR;
    }
    if(capacity == 0) {
        return 0;
    }
    if(!buf) {
        return uapi::err::FAULT;
    }

    const Paddr pt = current_proc.pagetable();
    const Vaddr buf_va = syscall::user_vaddr(buf);
    size_t total = 0;

    while(total < capacity) {
        const size_t chunk = std::min(capacity - total, READDIR_STAGE_ENTRIES);
        const size_t chunk_bytes = chunk * sizeof(uapi::dir_entry);
        const size_t byte_offset = total * sizeof(uapi::dir_entry);
        if(!vm::u::is_mapped(pt, buf_va + byte_offset, chunk_bytes, riscv::PTE_R | riscv::PTE_W)) {
            return total > 0 ? static_cast<int64_t>(total) : uapi::err::FAULT;
        }

        fs::dir_entry fs_stage[READDIR_STAGE_ENTRIES]{};
        const Result<size_t> n = file->read_dir(std::span<fs::dir_entry>{fs_stage, chunk});
        if(!n.has_value()) {
            return total > 0 ? static_cast<int64_t>(total) : n.error();
        }
        if(*n == 0) {
            break;
        }

        uapi::dir_entry wire_stage[READDIR_STAGE_ENTRIES]{};
        for(size_t i = 0; i < *n; ++i) {
            wire_stage[i] = to_uapi_stat(fs_stage[i]);
        }

        if(!vm::copy_to_user(pt,
                             buf_va + byte_offset,
                             wire_stage,
                             (*n) * sizeof(uapi::dir_entry))) {
            return total > 0 ? static_cast<int64_t>(total) : uapi::err::FAULT;
        }
        total += *n;
        if(*n < chunk) {
            break;
        }
    }

    return static_cast<int64_t>(total);
}

extern "C" int64_t sys_remove(uapi::UserPtr<const char> path, size_t path_len) noexcept {
    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    fs::PathBuf path_buf{};
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, path, path_len, path_buf));

    const proc::Process::vfs_context ctx = current_proc.vfs();
    if(!ctx.ns || !ctx.cwd) {
        return uapi::err::NOENT;
    }

    return to_errno(ctx.ns->remove(*ctx.cwd, path_buf.view()));
}

extern "C" int64_t sys_rename(uapi::UserPtr<const char> old_path,
                              size_t old_len,
                              uapi::UserPtr<const char> new_path,
                              size_t new_len) noexcept {
    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    fs::PathBuf old_buf{};
    fs::PathBuf new_buf{};
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, old_path, old_len, old_buf));
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, new_path, new_len, new_buf));

    const proc::Process::vfs_context ctx = current_proc.vfs();
    if(!ctx.ns || !ctx.cwd) {
        return uapi::err::NOENT;
    }

    const BasicPath<fs::PATH_MAX> old_norm =
        SEELE_TRY_ERRNO(fs::resolve_path(ctx.cwd->path(), old_buf.view()));
    const BasicPath<fs::PATH_MAX> new_norm =
        SEELE_TRY_ERRNO(fs::resolve_path(ctx.cwd->path(), new_buf.view()));

    const std::string_view old_name = old_norm.filename();
    const std::string_view new_name = new_norm.filename();
    if(old_name.empty() || new_name.empty()) {
        return uapi::err::INVAL;
    }

    if(old_norm.parent_path() != new_norm.parent_path()) {
        return uapi::err::XDEV;
    }

    const fs::stat_update update{.name = fs::NameBuf{new_name}};
    return to_errno(ctx.ns->wstat(old_norm.view(), update));
}

extern "C" int64_t sys_truncate(uapi::UserPtr<const char> path,
                                size_t path_len,
                                int64_t length) noexcept {
    if(length < 0) {
        return uapi::err::INVAL;
    }

    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    fs::PathBuf path_buf{};
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, path, path_len, path_buf));

    const proc::Process::vfs_context ctx = current_proc.vfs();
    if(!ctx.ns || !ctx.cwd) {
        return uapi::err::NOENT;
    }

    const fs::stat_update update{.length = static_cast<uint64_t>(length)};
    return to_errno(ctx.ns->wstat(*ctx.cwd, path_buf.view(), update));
}

extern "C" int64_t sys_ftruncate(uapi::Fd fd, int64_t length) noexcept {
    RefPtr<fs::OpenFile> file = syscall::current_process().fds().get<RefPtr<fs::OpenFile>>(fd);
    if(!file || !fs::can_write(file->mode())) {
        return uapi::err::BADF;
    }
    if(length < 0) {
        return uapi::err::INVAL;
    }

    const fs::stat_update update{.length = static_cast<uint64_t>(length)};
    return to_errno(file->wstat(update));
}

extern "C" int64_t sys_chdir(uapi::UserPtr<const char> path, size_t path_len) noexcept {
    proc::Process& current_proc = syscall::current_process();
    const Paddr pt = current_proc.pagetable();

    fs::PathBuf path_buf{};
    SEELE_TRY_VOID_ERRNO(syscall::copy_user_path(pt, path, path_len, path_buf));

    const proc::Process::vfs_context ctx = current_proc.vfs();
    if(!ctx.ns || !ctx.cwd) {
        return uapi::err::NOENT;
    }

    RefPtr<fs::Chan> next = SEELE_TRY_ERRNO(ctx.ns->walk(*ctx.cwd, path_buf.view()));
    if(!next->is_dir()) {
        return uapi::err::NOTDIR;
    }

    current_proc.set_cwd(std::move(next));
    return 0;
}

extern "C" int64_t sys_getcwd(uapi::UserPtr<char> buf, size_t size) noexcept {
    if(size == 0) {
        return uapi::err::INVAL;
    }
    if(!buf) {
        return uapi::err::FAULT;
    }

    proc::Process& current_proc = syscall::current_process();
    RefPtr<fs::Chan> cwd = current_proc.cwd();
    if(!cwd) {
        return uapi::err::NOENT;
    }

    const std::string_view cwd_path = cwd->path();
    const size_t needed = cwd_path.size() + 1;
    if(size < needed) {
        return uapi::err::RANGE;
    }

    const Paddr pt = current_proc.pagetable();
    const Vaddr dst_va = syscall::user_vaddr(buf);
    if(!vm::u::is_mapped(pt, dst_va, needed, riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    char stage[fs::PATH_MAX + 1]{};
    SEELE_ASSERT(cwd_path.size() <= fs::PATH_MAX, "sys_getcwd: cwd path exceeds PATH_MAX");
    if(!cwd_path.empty()) {
        memcpy(stage, cwd_path.data(), cwd_path.size());
    }
    stage[cwd_path.size()] = '\0';

    if(!vm::copy_to_user(pt, dst_va, stage, needed)) {
        return uapi::err::FAULT;
    }
    return static_cast<int64_t>(needed);
}

}  // namespace uapi::abi
