#pragma once

// Kernel ELF64 segment loader.
//
// Streams and validates an ELF64 RISC-V executable directly from a VFS
// `fs::OpenFile`, maps its `PT_LOAD` segments into a private process page
// table under `vm::u` (preserving W^X and zeroing `.bss`), and issues
// `fence.i`. User stack allocation and initial SysV stack layout belong to
// `proc/exec.h`.

#include "fs/open_file.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "util/result.h"

namespace elf {

struct loaded_elf {
    vm::UniquePageTable pagetable{};
    Vaddr entry{};
};

// Allocate a private user process page table via `vm::create_process_pagetable()`,
// stream-load `file`'s `PT_LOAD` segments into it, issue `fence.i`, and return
// the owning image. On failure, all mapped pages and the root table are
// automatically freed and a negative `uapi::err::*` code is returned (`ISDIR`
// for directories, `NOEXEC` for streams or malformed ELF images, `NOMEM` on
// allocation failure, or underlying I/O error from `pread`/`stat`).
[[nodiscard]] Result<loaded_elf> load_user_elf(fs::OpenFile& file) noexcept;

}  // namespace elf
