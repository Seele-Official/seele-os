#include "proc/elf_format.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string.h>

#include "arch/riscv.h"
#include "mm/addr.h"

namespace elf {
namespace {

[[nodiscard]] bool valid_segment_flags(uint32_t flags) noexcept {
    const bool r = (flags & PF_R) != 0;
    const bool w = (flags & PF_W) != 0;
    const bool x = (flags & PF_X) != 0;
    if(!r && !w && !x) {
        return false;
    }
    // Sv39 forbids W without R, and kernel policy enforces W^X.
    if(w && (!r || x)) {
        return false;
    }
    return true;
}

}  // namespace

Error Validator::begin(const elf64_ehdr& ehdr,
                       uint64_t file_size,
                       Vaddr min_va,
                       Vaddr max_va) noexcept {
    *this = Validator{};

    if(file_size < sizeof(elf64_ehdr)) {
        return Error::Truncated;
    }
    if(ehdr.e_ident[0] != 0x7f || ehdr.e_ident[1] != 'E' || ehdr.e_ident[2] != 'L' ||
       ehdr.e_ident[3] != 'F') {
        return Error::BadMagic;
    }
    if(ehdr.e_ident[4] != ELFCLASS64) {
        return Error::BadClass;
    }
    if(ehdr.e_ident[5] != ELFDATA2LSB) {
        return Error::BadEndian;
    }
    if(ehdr.e_ident[6] != EV_CURRENT || ehdr.e_version != EV_CURRENT) {
        return Error::BadVersion;
    }
    if(ehdr.e_type != ET_EXEC) {
        return Error::BadType;
    }
    if(ehdr.e_machine != EM_RISCV) {
        return Error::BadMachine;
    }

    if(ehdr.e_phnum == 0 || ehdr.e_phentsize < sizeof(elf64_phdr)) {
        return Error::BadPhdrTable;
    }
    if(ehdr.e_phoff > file_size ||
       static_cast<uint64_t>(ehdr.e_phnum) > (file_size - ehdr.e_phoff) / ehdr.e_phentsize) {
        return Error::BadPhdrTable;
    }

    if(!is_page_aligned(min_va) || !is_page_aligned(max_va) || min_va >= max_va) {
        return Error::BadSegmentBounds;
    }

    m_file_size = file_size;
    m_min_va = min_va;
    m_max_va = max_va;
    m_phoff = ehdr.e_phoff;
    m_phentsize = ehdr.e_phentsize;
    m_phnum = ehdr.e_phnum;
    m_info.entry = vaddr(ehdr.e_entry);
    return Error::Ok;
}

Error Validator::add_phdr(const elf64_phdr& phdr) noexcept {
    if(phdr.p_type != PT_LOAD) {
        return Error::Ok;
    }
    if(phdr.p_filesz > phdr.p_memsz) {
        return Error::BadSegmentBounds;
    }
    if(phdr.p_memsz == 0) {
        return Error::Ok;
    }
    if(phdr.p_offset > m_file_size || phdr.p_filesz > m_file_size - phdr.p_offset) {
        return Error::BadSegmentBounds;
    }
    if(!valid_segment_flags(phdr.p_flags)) {
        return Error::BadSegmentFlags;
    }

    const Vaddr seg_va = vaddr(phdr.p_vaddr);
    if(!range_fits(seg_va, phdr.p_memsz)) {
        return Error::BadSegmentBounds;
    }
    const Vaddr seg_end = seg_va + phdr.p_memsz;
    if(to_uint64(seg_end) > UINT64_MAX - riscv::PGOFFSET_MASK) {
        return Error::BadSegmentBounds;
    }

    const Vaddr page_begin = align_down(seg_va);
    const Vaddr page_end = align_up(seg_end);
    if(page_begin < m_min_va || page_end > m_max_va) {
        return Error::BadSegmentBounds;
    }

    for(size_t prev = 0; prev < m_info.segment_count; ++prev) {
        if(ranges_overlap(page_begin,
                          page_end,
                          m_info.segments[prev].page_begin,
                          m_info.segments[prev].page_end)) {
            return Error::SegmentOverlap;
        }
    }

    if(m_info.segment_count == MAX_LOAD_SEGMENTS) {
        return Error::TooManySegments;
    }

    m_info.segments[m_info.segment_count++] = load_segment{
        .va = seg_va,
        .page_begin = page_begin,
        .page_end = page_end,
        .offset = phdr.p_offset,
        .filesz = phdr.p_filesz,
        .memsz = phdr.p_memsz,
        .flags = phdr.p_flags,
    };

    if((phdr.p_flags & PF_X) != 0 && range_contains(seg_va, seg_end, m_info.entry)) {
        m_entry_in_exec_segment = true;
    }

    return Error::Ok;
}

Error Validator::finish(image_info& out) const noexcept {
    if(m_info.segment_count == 0) {
        out = image_info{};
        return Error::NoLoadSegments;
    }
    if(!m_entry_in_exec_segment) {
        out = image_info{};
        return Error::BadEntry;
    }
    out = m_info;
    return Error::Ok;
}

Error validate(std::span<const std::byte> image,
               Vaddr min_va,
               Vaddr max_va,
               image_info& out) noexcept {
    out = image_info{};

    if(image.size() < sizeof(elf64_ehdr)) {
        return Error::Truncated;
    }

    elf64_ehdr ehdr{};
    memcpy(&ehdr, image.data(), sizeof(ehdr));

    Validator validator{};
    if(const Error err = validator.begin(ehdr, image.size(), min_va, max_va); err != Error::Ok) {
        return err;
    }

    for(uint16_t i = 0; i < validator.phnum(); ++i) {
        const uint64_t phdr_off =
            validator.phoff() + static_cast<uint64_t>(i) * validator.phentsize();
        elf64_phdr phdr{};
        memcpy(&phdr, image.data() + phdr_off, sizeof(phdr));
        if(const Error err = validator.add_phdr(phdr); err != Error::Ok) {
            return err;
        }
    }

    return validator.finish(out);
}

}  // namespace elf
