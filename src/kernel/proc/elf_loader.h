#pragma once

// Kernel ELF64 user-image loader.
//
// Validates an ELF64 RISC-V executable, maps its PT_LOAD segments into a
// private process page table under `vm::u` (preserving W^X and zeroing .bss),
// maps the initial guarded user stack, and issues `fence.i`.

#include <cstddef>
#include <optional>
#include <span>

#include "mm/addr.h"
#include "mm/vm.h"

namespace elf {

struct loaded_user_image {
    vm::UniquePageTable pagetable{};
    Vaddr entry{};
    Vaddr user_sp{};
};

// Allocate a private user process page table via `vm::create_process_pagetable()`,
// load `image` and an initial user stack into it, and return the owning image.
// On failure, all mapped pages and the root table are automatically freed and
// `std::nullopt` is returned.
[[nodiscard]] std::optional<loaded_user_image>
    load_user_elf(std::span<const std::byte> image) noexcept;

}  // namespace elf
