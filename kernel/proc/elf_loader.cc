#include "proc/elf_loader.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <utility>
#include <string.h>

#include "arch/riscv.h"
#include "diag/console.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "proc/elf_format.h"
#include "uapi/syscall.h"
#include "util/result.h"

namespace elf {
namespace {

constexpr size_t PHDR_BATCH_COUNT = 16;

[[nodiscard]] uint64_t segment_pte_perm(uint32_t flags) noexcept {
    uint64_t perm = 0;
    if((flags & PF_R) != 0) {
        perm |= riscv::PTE_R;
    }
    if((flags & PF_W) != 0) {
        perm |= riscv::PTE_W;
    }
    if((flags & PF_X) != 0) {
        perm |= riscv::PTE_X;
    }
    return perm;
}

[[nodiscard]] Result<void> pread_exact(fs::OpenFile& file,
                                       uint64_t offset,
                                       std::span<std::byte> out) noexcept {
    size_t done = 0;
    while(done < out.size()) {
        const size_t n = SEELE_TRY(file.pread(offset + done, out.subspan(done)));
        if(n == 0) {
            return std::unexpected(uapi::err::NOEXEC);
        }
        done += n;
    }
    return {};
}

[[nodiscard]] Result<image_info> read_and_validate_headers(fs::OpenFile& file) noexcept {
    if(fs::is_dir(file.qid_info())) {
        return std::unexpected(uapi::err::ISDIR);
    }
    if(fs::is_stream(file.qid_info())) {
        return std::unexpected(uapi::err::NOEXEC);
    }

    const fs::stat_info st = SEELE_TRY(file.stat());
    if(st.length < sizeof(elf64_ehdr)) {
        return std::unexpected(uapi::err::NOEXEC);
    }

    elf64_ehdr ehdr{};
    SEELE_TRY_VOID(pread_exact(file, 0, std::as_writable_bytes(std::span{&ehdr, 1})));

    Validator validator{};
    if(const Error err = validator.begin(ehdr, st.length, vm::u::BASE, vm::u::LOAD_LIMIT);
       err != Error::Ok) {
        LOG_ERR("elf: failed to validate user image header: {}", err);
        return std::unexpected(uapi::err::NOEXEC);
    }

    const uint64_t phoff = validator.phoff();
    const uint16_t phentsize = validator.phentsize();
    const uint16_t phnum = validator.phnum();

    if(phentsize == sizeof(elf64_phdr)) {
        elf64_phdr batch[PHDR_BATCH_COUNT]{};
        for(uint16_t i = 0; i < phnum;) {
            const size_t count = std::min<size_t>(phnum - i, PHDR_BATCH_COUNT);
            const uint64_t off = phoff + static_cast<uint64_t>(i) * sizeof(elf64_phdr);
            SEELE_TRY_VOID(pread_exact(file, off, std::as_writable_bytes(std::span{batch, count})));
            for(size_t j = 0; j < count; ++j) {
                if(const Error err = validator.add_phdr(batch[j]); err != Error::Ok) {
                    LOG_ERR("elf: failed to validate user program header: {}", err);
                    return std::unexpected(uapi::err::NOEXEC);
                }
            }
            i = static_cast<uint16_t>(i + count);
        }
    } else {
        for(uint16_t i = 0; i < phnum; ++i) {
            const uint64_t off = phoff + static_cast<uint64_t>(i) * phentsize;
            elf64_phdr phdr{};
            SEELE_TRY_VOID(pread_exact(file, off, std::as_writable_bytes(std::span{&phdr, 1})));
            if(const Error err = validator.add_phdr(phdr); err != Error::Ok) {
                LOG_ERR("elf: failed to validate user program header: {}", err);
                return std::unexpected(uapi::err::NOEXEC);
            }
        }
    }

    image_info info{};
    if(const Error err = validator.finish(info); err != Error::Ok) {
        LOG_ERR("elf: failed to validate user image: {}", err);
        return std::unexpected(uapi::err::NOEXEC);
    }
    return info;
}

}  // namespace

Result<loaded_elf> load_user_elf(fs::OpenFile& file) noexcept {
    const image_info info = SEELE_TRY(read_and_validate_headers(file));

    vm::UniquePageTable user_pt = vm::create_process_pagetable();

    for(const load_segment& seg: info.load_segments()) {
        const uint64_t perm = segment_pte_perm(seg.flags);
        const Vaddr file_end = seg.va + seg.filesz;

        for(Vaddr page_va = seg.page_begin; page_va < seg.page_end; page_va += riscv::PGSIZE) {
            phymem::UniquePage page = phymem::alloc();
            if(!page) {
                LOG_ERR("elf: out of memory allocating user segment page");
                return std::unexpected(uapi::err::NOMEM);
            }

            auto* const dst = to_pointer<std::byte>(vm::k::p2v(page.get()));
            memset(dst, 0, riscv::PGSIZE);

            const Vaddr page_end = page_va + riscv::PGSIZE;
            const Vaddr copy_begin = (page_va > seg.va) ? page_va : seg.va;
            const Vaddr copy_end = (page_end < file_end) ? page_end : file_end;
            if(copy_begin < copy_end) {
                const uint64_t dst_off = copy_begin - page_va;
                const uint64_t src_off = seg.offset + (copy_begin - seg.va);
                const size_t copy_len = copy_end - copy_begin;
                SEELE_TRY_VOID(
                    pread_exact(file, src_off, std::span<std::byte>{dst + dst_off, copy_len}));
            }

            if(!vm::u::map(user_pt.get(), page_va, std::move(page), perm)) {
                LOG_ERR("elf: out of memory mapping user segment page");
                return std::unexpected(uapi::err::NOMEM);
            }
        }
    }

    // Make freshly copied user instruction pages visible to instruction fetch.
    riscv::fence_i();

    return loaded_elf{
        .pagetable = std::move(user_pt),
        .entry = info.entry,
    };
}

}  // namespace elf
