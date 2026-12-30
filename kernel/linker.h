#pragma once

#include <cstddef>

// Linker-defined kernel image and boot-stack section boundaries (linker.ld).
//
// Each permission group starts on a 4 KiB page boundary (riscv::PGSIZE):
//   .text                         R+X
//   .rodata (incl. .srodata)      R
//   .data + .init_array + .bss    R+W
// The .stack boot-stack pool sits after _end as a separate page-aligned range.
namespace linker {

namespace symbols {

extern "C" {
    extern std::byte _start[];
    extern std::byte _end[];  // page-aligned end of the kernel image

    extern std::byte __text_start[];
    extern std::byte __text_end[];

    extern std::byte __rodata_start[];
    extern std::byte __rodata_end[];

    extern std::byte __data_start[];
    extern std::byte __data_end[];

    extern std::byte __init_array_start[];
    extern std::byte __init_array_end[];

    extern std::byte __bss_start[];
    extern std::byte __bss_end[];

    extern std::byte __boot_stack_start[];
    extern std::byte __boot_stack_end[];
}

}  // namespace symbols

// Half-open [start, end) range of a linker-placed section. `start` is page
// aligned for group-leading sections (TEXT, RODATA, DATA, BOOT_STACK); packed
// sections may start mid-page.
struct Section {
    std::byte* start;
    std::byte* end;

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return static_cast<std::size_t>(this->end - this->start);
    }
};

constexpr Section IMAGE{symbols::_start, symbols::_end};
constexpr Section TEXT{symbols::__text_start, symbols::__text_end};
constexpr Section RODATA{symbols::__rodata_start, symbols::__rodata_end};
constexpr Section DATA{symbols::__data_start, symbols::__data_end};
constexpr Section INIT_ARRAY{symbols::__init_array_start, symbols::__init_array_end};
constexpr Section BSS{symbols::__bss_start, symbols::__bss_end};
constexpr Section BOOT_STACK{symbols::__boot_stack_start, symbols::__boot_stack_end};

}  // namespace linker
