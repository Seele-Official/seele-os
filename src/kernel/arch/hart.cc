#include "arch/hart.h"

#include "arch/riscv.h"
#include "diag/panic.h"

using namespace riscv::registers;

namespace {

// Per-hart firmware hardware hartid, indexed by dense cpuid().
//
// `_entry` assigns cpuid 0 to the coldboot hart and `_secondary_entry` takes
// dense cpuid 1, 2, ... from SBI HSM `hart_start()` opaque, so cpuid() is
// always in [0, MAX_HARTS) and never the sparse hardware hartid. The secondary
// entry stub parks any out-of-range cpuid, keeping PerHart<T> indexing in
// bounds.
constinit PerHart<uint64_t> g_hartids{};

}  // namespace

uint64_t cpuid() noexcept {
    return riscv::read(tp);
}

namespace hart {

void init(uint64_t hardware_hartid) noexcept {
    SEELE_ASSERT(!riscv::is_intr_on(), "hart::init() with interrupts enabled");
    g_hartids.local() = hardware_hartid;
}

uint64_t hartid() noexcept {
    return g_hartids.local();
}

}  // namespace hart
