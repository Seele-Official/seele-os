#pragma once

// Kernel-lifetime root VFS namespace initialization and accessor.

#include "fs/namespace.h"
#include "util/ref_ptr.h"

namespace fs {

// Initialize the kernel root namespace (`/` backed by `FatFs` mounted from the
// GPT `riscv64-root` partition, `/dev` mounted with `DevFs`, and `/tmp` mounted
// with `MemFs`). Must be called once from the boot-hart kernel initialization
// thread (`kernel_init`) after `drivers::probe_all()`, with interrupts enabled
// and a current thread.
void init() noexcept;

// Return a retained reference to the kernel root `Namespace`.
// Precondition: `fs::init()` has completed.
[[nodiscard]] RefPtr<Namespace> root_namespace() noexcept;

}  // namespace fs
