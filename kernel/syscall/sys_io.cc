#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <utility>

#include "arch/riscv.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "proc/process.h"
#include "syscall/uaccess.h"
#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace {

constexpr size_t STREAM_READ_STAGE_SIZE = 128;
constexpr size_t STREAM_WRITE_STAGE_SIZE = 128;
constexpr size_t STREAM_MAX_WRITE_BYTES = 4096;
constexpr size_t FILE_STAGE_SIZE = 512;
constexpr size_t MAX_FILE_IO_BYTES = 65536;

[[nodiscard]] int64_t
    read_stream(fs::OpenFile& file, Paddr pt, Vaddr buf_va, size_t count) noexcept {
    const size_t page_rem =
        riscv::PGSIZE - static_cast<size_t>(to_uint64(buf_va) & (riscv::PGSIZE - 1));
    size_t chunk = std::min(count, STREAM_READ_STAGE_SIZE);
    if(page_rem < chunk) {
        chunk = page_rem;
    }

    if(!vm::u::is_mapped(pt, buf_va, chunk, riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    std::byte stage[STREAM_READ_STAGE_SIZE]{};
    const size_t received = SEELE_TRY_ERRNO(file.read(std::span<std::byte>{stage, chunk}));
    if(received == 0) {
        return 0;
    }
    if(!vm::copy_to_user(pt, buf_va, stage, received)) {
        return uapi::err::FAULT;
    }
    return static_cast<int64_t>(received);
}

[[nodiscard]] int64_t
    read_regular(fs::OpenFile& file, Paddr pt, Vaddr buf_va, size_t count) noexcept {
    const size_t total = std::min(count, MAX_FILE_IO_BYTES);
    std::byte stage[FILE_STAGE_SIZE]{};
    size_t done = 0;

    while(done < total) {
        const size_t chunk = std::min(total - done, FILE_STAGE_SIZE);
        if(!vm::u::is_mapped(pt, buf_va + done, chunk, riscv::PTE_R | riscv::PTE_W)) {
            return done > 0 ? static_cast<int64_t>(done) : uapi::err::FAULT;
        }
        const Result<size_t> n = file.read(std::span<std::byte>{stage, chunk});
        if(!n.has_value()) {
            return done > 0 ? static_cast<int64_t>(done) : n.error();
        }
        if(*n == 0) {
            break;
        }
        if(!vm::copy_to_user(pt, buf_va + done, stage, *n)) {
            return done > 0 ? static_cast<int64_t>(done) : uapi::err::FAULT;
        }
        done += *n;
        if(*n < chunk) {
            break;
        }
    }

    return static_cast<int64_t>(done);
}

}  // namespace

namespace uapi::abi {

extern "C" int64_t sys_read(uapi::Fd fd, uapi::UserPtr<void> buf, size_t count) noexcept {
    proc::Process& current_proc = syscall::current_process();
    RefPtr<fs::OpenFile> file = current_proc.fds().get<RefPtr<fs::OpenFile>>(fd);
    if(!file || !fs::can_read(file->mode())) {
        return uapi::err::BADF;
    }
    if(fs::is_dir(file->qid_info())) {
        return uapi::err::ISDIR;
    }
    if(count == 0) {
        return 0;
    }

    const Paddr pt = current_proc.pagetable();
    const Vaddr buf_va = syscall::user_vaddr(buf);
    if(!vm::u::contains(buf_va, count)) {
        return uapi::err::FAULT;
    }

    if(file->is_stream()) {
        return read_stream(*file, pt, buf_va, count);
    }
    return read_regular(*file, pt, buf_va, count);
}

extern "C" int64_t sys_write(uapi::Fd fd, uapi::UserPtr<const void> buf, size_t count) noexcept {
    proc::Process& current_proc = syscall::current_process();
    RefPtr<fs::OpenFile> file = current_proc.fds().get<RefPtr<fs::OpenFile>>(fd);
    if(!file || !fs::can_write(file->mode())) {
        return uapi::err::BADF;
    }
    if(fs::is_dir(file->qid_info())) {
        return uapi::err::ISDIR;
    }
    if(count == 0) {
        return 0;
    }

    const Paddr pt = current_proc.pagetable();
    const Vaddr buf_va = syscall::user_vaddr(buf);
    if(!vm::u::contains(buf_va, count)) {
        return uapi::err::FAULT;
    }

    const bool is_stream = file->is_stream();
    const size_t total = std::min(count, is_stream ? STREAM_MAX_WRITE_BYTES : MAX_FILE_IO_BYTES);
    const size_t stage_cap = is_stream ? STREAM_WRITE_STAGE_SIZE : FILE_STAGE_SIZE;

    std::byte stage[FILE_STAGE_SIZE]{};
    size_t done = 0;

    while(done < total) {
        const size_t chunk = std::min(total - done, stage_cap);
        if(!vm::copy_from_user(pt, stage, buf_va + done, chunk)) {
            return done > 0 ? static_cast<int64_t>(done) : uapi::err::FAULT;
        }
        const Result<size_t> written = file->write(std::span<const std::byte>{stage, chunk});
        if(!written.has_value()) {
            return done > 0 ? static_cast<int64_t>(done) : written.error();
        }
        done += *written;
        if(*written < chunk) {
            break;
        }
    }

    return static_cast<int64_t>(done);
}

extern "C" int64_t
    sys_pread(uapi::Fd fd, uapi::UserPtr<void> buf, size_t count, int64_t offset) noexcept {
    proc::Process& current_proc = syscall::current_process();
    RefPtr<fs::OpenFile> file = current_proc.fds().get<RefPtr<fs::OpenFile>>(fd);
    if(!file || !fs::can_read(file->mode())) {
        return uapi::err::BADF;
    }
    if(fs::is_dir(file->qid_info())) {
        return uapi::err::ISDIR;
    }
    if(file->is_stream()) {
        return uapi::err::SPIPE;
    }
    if(offset < 0) {
        return uapi::err::INVAL;
    }
    if(count == 0) {
        return 0;
    }

    const Paddr pt = current_proc.pagetable();
    const Vaddr buf_va = syscall::user_vaddr(buf);
    if(!vm::u::contains(buf_va, count)) {
        return uapi::err::FAULT;
    }

    const size_t total = std::min(count, MAX_FILE_IO_BYTES);
    const uint64_t base_offset = static_cast<uint64_t>(offset);
    std::byte stage[FILE_STAGE_SIZE]{};
    size_t done = 0;

    while(done < total) {
        const size_t chunk = std::min(total - done, FILE_STAGE_SIZE);
        if(!vm::u::is_mapped(pt, buf_va + done, chunk, riscv::PTE_R | riscv::PTE_W)) {
            return done > 0 ? static_cast<int64_t>(done) : uapi::err::FAULT;
        }
        const Result<size_t> n =
            file->pread(base_offset + done, std::span<std::byte>{stage, chunk});
        if(!n.has_value()) {
            return done > 0 ? static_cast<int64_t>(done) : n.error();
        }
        if(*n == 0) {
            break;
        }
        if(!vm::copy_to_user(pt, buf_va + done, stage, *n)) {
            return done > 0 ? static_cast<int64_t>(done) : uapi::err::FAULT;
        }
        done += *n;
        if(*n < chunk) {
            break;
        }
    }

    return static_cast<int64_t>(done);
}

extern "C" int64_t
    sys_pwrite(uapi::Fd fd, uapi::UserPtr<const void> buf, size_t count, int64_t offset) noexcept {
    proc::Process& current_proc = syscall::current_process();
    RefPtr<fs::OpenFile> file = current_proc.fds().get<RefPtr<fs::OpenFile>>(fd);
    if(!file || !fs::can_write(file->mode())) {
        return uapi::err::BADF;
    }
    if(fs::is_dir(file->qid_info())) {
        return uapi::err::ISDIR;
    }
    if(file->is_stream()) {
        return uapi::err::SPIPE;
    }
    if(offset < 0) {
        return uapi::err::INVAL;
    }
    if(count == 0) {
        return 0;
    }

    const Paddr pt = current_proc.pagetable();
    const Vaddr buf_va = syscall::user_vaddr(buf);
    if(!vm::u::contains(buf_va, count)) {
        return uapi::err::FAULT;
    }

    const size_t total = std::min(count, MAX_FILE_IO_BYTES);
    const uint64_t base_offset = static_cast<uint64_t>(offset);
    std::byte stage[FILE_STAGE_SIZE]{};
    size_t done = 0;

    while(done < total) {
        const size_t chunk = std::min(total - done, FILE_STAGE_SIZE);
        if(!vm::copy_from_user(pt, stage, buf_va + done, chunk)) {
            return done > 0 ? static_cast<int64_t>(done) : uapi::err::FAULT;
        }
        const Result<size_t> written =
            file->pwrite(base_offset + done, std::span<const std::byte>{stage, chunk});
        if(!written.has_value()) {
            return done > 0 ? static_cast<int64_t>(done) : written.error();
        }
        done += *written;
        if(*written < chunk) {
            break;
        }
    }

    return static_cast<int64_t>(done);
}

extern "C" int64_t sys_lseek(uapi::Fd fd, int64_t offset, uint32_t whence) noexcept {
    RefPtr<fs::OpenFile> file = syscall::current_process().fds().get<RefPtr<fs::OpenFile>>(fd);
    if(!file) {
        return uapi::err::BADF;
    }
    if(whence != uapi::SEEK_SET && whence != uapi::SEEK_CUR && whence != uapi::SEEK_END) {
        return uapi::err::INVAL;
    }

    constexpr uint64_t MAX_SEEK_OFFSET = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    const uint64_t pos =
        SEELE_TRY_ERRNO(file->seek(offset, static_cast<fs::SeekWhence>(whence), MAX_SEEK_OFFSET));
    return static_cast<int64_t>(pos);
}

extern "C" int64_t sys_close(uapi::Fd fd) noexcept {
    if(!syscall::is_valid_fd(fd)) {
        return uapi::err::BADF;
    }
    return syscall::current_process().fds().close(fd) ? 0 : uapi::err::BADF;
}

extern "C" int64_t sys_dup(uapi::Fd oldfd) noexcept {
    const Result<uapi::Fd> newfd = syscall::current_process().fds().dup(oldfd);
    if(!newfd.has_value()) {
        return newfd.error();
    }
    return static_cast<int64_t>(*newfd);
}

extern "C" int64_t sys_dup2(uapi::Fd oldfd, uapi::Fd newfd) noexcept {
    const Result<uapi::Fd> res = syscall::current_process().fds().dup2(oldfd, newfd);
    if(!res.has_value()) {
        return res.error();
    }
    return static_cast<int64_t>(*res);
}

}  // namespace uapi::abi
