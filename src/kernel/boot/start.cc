// S-mode bootstrap.
//
// _entry and _secondary_entry (start.S) run without a stack, pick the per-hart
// boot stack and dense cpuid, and only then reach boot_entry() /
// secondary_entry(), so this file is ordinary C++ and is allowed to use the
// stack. OpenSBI already configured M-mode (PMP, trap delegation, counters,
// envcfg); this file only initializes S-mode baseline CSRs before handing off to
// kmain() / kmain_secondary().
#include <cstddef>
#include <cstdint>

#include "arch/hart.h"
#include "arch/riscv.h"
#include "boot/stack.h"
#include "mm/addr.h"

// S-mode kernel entry points, implemented in kmain.cc. `dtb` is the physical
// address of the blob OpenSBI passed in a1; it is typed here so it cannot be
// swapped with `hartid`, the other same-sized word of the handoff.
extern "C" [[noreturn]] void kmain(uint64_t hartid, Paddr dtb);
extern "C" [[noreturn]] void kmain_secondary(uint64_t hartid);

namespace {

using namespace riscv;
using namespace riscv::registers;

void init_s_mode_csr() noexcept {
    // sstatus.FS = Initial: without this any F/D instruction traps, even though
    // the hart implements them. FP context save/restore is not implemented yet.
    // FS is a two-bit field, so it is cleared before being set: setting bit 13
    // on top of an existing Dirty (0b11) would leave it Dirty.
    csrc(sstatus, csr::sstatus::FS_MASK);
    csrs(sstatus, csr::sstatus::FS_INITIAL);

    // Defensive: ensure paging starts in Bare mode before kmain() builds the
    // shared kernel page table and enables Sv39 (vm::k::init / vm::enable).
    csrw(satp, 0);
}

}  // namespace

extern "C" {
    // The boot stack pool, laid out as boot::stack_offset() and
    // boot::stack_size() describe: one stack for cpuid 0 followed by one slice
    // per possible secondary cpuid (1..STACK_COUNT-1). Keeping it as a single
    // flat array also works cleanly when STACK_COUNT == 1 (no zero-sized array).
    struct boot_stack_pool {
        alignas(riscv::PGSIZE) std::byte storage[boot::POOL_SIZE];
    };

    // Its own input section so linker.ld can put it in the page-aligned .stack
    // output section after _end. The output section is NOLOAD: a stack does not
    // need initial contents, so it takes no file space.
    boot_stack_pool boot_stacks __attribute__((section(".stack")));
}

static_assert(boot::pool_size(0) == 0);
static_assert(boot::pool_size(1) == boot::BOOT_STACK_SIZE);
static_assert(boot::pool_size(boot::STACK_COUNT) == boot::POOL_SIZE);
static_assert(boot::stack_offset(0) == 0);
static_assert(sizeof(boot_stack_pool) == boot::POOL_SIZE);
static_assert(sizeof(boot_stack_pool) ==
              boot::stack_offset(boot::STACK_COUNT - 1) + boot::stack_size(boot::STACK_COUNT - 1));
static_assert(boot::STACK_COUNT == MAX_HARTS,
              "the boot stack pool must cover every cpuid PerHart<T> is indexed by");
static_assert(boot::STACK_COUNT >= 1, "the pool needs at least the boot hart's stack");
static_assert(SEELE_BOOT_STACK_SIZE % riscv::PGSIZE == 0 &&
                  SEELE_SECONDARY_STACK_SIZE % riscv::PGSIZE == 0,
              "each boot stack must be a whole number of pages");

extern "C" [[noreturn]] void boot_entry(uint64_t hartid, Paddr dtb) noexcept {
    init_s_mode_csr();
    kmain(hartid, dtb);
}

extern "C" [[noreturn]] void secondary_entry(uint64_t hartid) noexcept {
    init_s_mode_csr();
    kmain_secondary(hartid);
}
