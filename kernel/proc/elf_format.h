#pragma once

// Hardware-independent ELF64 RISC-V executable parser and validator.
//
// Validates static ET_EXEC ELF64 images against strict W^X, bounds, alignment,
// and non-overlap rules without touching page tables or physical memory, so the
// same code runs in both the kernel loader and isolated KTest cases.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "mm/addr.h"
#include "util/enum.h"

namespace elf {

constexpr uint8_t ELFCLASS64 = 2;
constexpr uint8_t ELFDATA2LSB = 1;
constexpr uint8_t EV_CURRENT = 1;
constexpr uint16_t ET_EXEC = 2;
constexpr uint16_t EM_RISCV = 243;

constexpr uint32_t PT_LOAD = 1;

constexpr uint32_t PF_X = 0x1;
constexpr uint32_t PF_W = 0x2;
constexpr uint32_t PF_R = 0x4;

struct elf64_ehdr {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

static_assert(sizeof(elf64_ehdr) == 64);
static_assert(sizeof(elf64_phdr) == 56);

enum class[[= enum_format{}]] Error : uint8_t {
    Ok[[= enum_label{"ok"}]] = 0,
    Truncated[[= enum_label{"truncated header"}]],
    BadMagic[[= enum_label{"invalid ELF magic"}]],
    BadClass[[= enum_label{"not ELF64"}]],
    BadEndian[[= enum_label{"not little-endian"}]],
    BadVersion[[= enum_label{"unsupported ELF version"}]],
    BadType[[= enum_label{"not ET_EXEC"}]],
    BadMachine[[= enum_label{"not EM_RISCV"}]],
    BadPhdrTable[[= enum_label{"invalid program header table"}]],
    NoLoadSegments[[= enum_label{"no PT_LOAD segments"}]],
    TooManySegments[[= enum_label{"too many PT_LOAD segments"}]],
    BadSegmentBounds[[= enum_label{"segment out of bounds or overflow"}]],
    BadSegmentFlags[[= enum_label{"invalid or non-W^X segment permissions"}]],
    SegmentOverlap[[= enum_label{"overlapping PT_LOAD page ranges"}]],
    BadEntry[[= enum_label{"entry point outside executable segment"}]],
};

[[nodiscard]] constexpr std::string_view error_name(Error err) noexcept {
    return enum_name(err, "unknown");
}

constexpr size_t MAX_LOAD_SEGMENTS = 16;

// One validated, non-empty PT_LOAD segment. `[page_begin, page_end)` is the
// 4 KiB page-rounded virtual range to map; file bytes [offset, offset + filesz)
// map starting at `va`, and [va + filesz, va + memsz) is zero-filled.
struct load_segment {
    Vaddr va{};
    Vaddr page_begin{};
    Vaddr page_end{};
    uint64_t offset = 0;
    uint64_t filesz = 0;
    uint64_t memsz = 0;
    uint32_t flags = 0;
};

struct image_info {
    Vaddr entry{};
    load_segment segments[MAX_LOAD_SEGMENTS]{};
    size_t segment_count = 0;

    [[nodiscard]] constexpr std::span<const load_segment> load_segments() const noexcept {
        return {this->segments, this->segment_count};
    }
};

// Incremental validator for ELF64 RISC-V executables. Call `begin()` with the
// ELF header, feed each program header via `add_phdr()`, and call `finish()` to
// finalize `image_info`.
class Validator {
public:
    [[nodiscard]] Error
        begin(const elf64_ehdr& ehdr, uint64_t file_size, Vaddr min_va, Vaddr max_va) noexcept;

    [[nodiscard]] Error add_phdr(const elf64_phdr& phdr) noexcept;

    [[nodiscard]] Error finish(image_info& out) const noexcept;

    [[nodiscard]] uint64_t phoff() const noexcept {
        return m_phoff;
    }

    [[nodiscard]] uint16_t phentsize() const noexcept {
        return m_phentsize;
    }

    [[nodiscard]] uint16_t phnum() const noexcept {
        return m_phnum;
    }

private:
    uint64_t m_file_size = 0;
    Vaddr m_min_va{};
    Vaddr m_max_va{};
    uint64_t m_phoff = 0;
    uint16_t m_phentsize = 0;
    uint16_t m_phnum = 0;
    image_info m_info{};
    bool m_entry_in_exec_segment = false;
};

// Parse and validate an ELF64 RISC-V executable against allowed virtual range
// `[min_va, max_va)` (both must be page aligned with `min_va < max_va`).
// On `Error::Ok`, `out` receives the entry point and validated PT_LOAD list.
[[nodiscard]] Error validate(std::span<const std::byte> image,
                             Vaddr min_va,
                             Vaddr max_va,
                             image_info& out) noexcept;

}  // namespace elf
