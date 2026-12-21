#include "arch/hart.h"

#include "arch/riscv.h"
#include "diag/panic.h"

using namespace riscv::registers;

namespace {

// Per-hart firmware hardware hartid, indexed by dense cpuid().
//
// _entry hands out cpuid 0 to the boot hart and 1, 2, ... to the secondaries in
// arrival order, so cpuid() is always in [0, MAX_HARTS) and never the sparse
// hardware hartid. The entry stub parks a hart that finds no stack slot, which
// keeps PerHart<T> indexing in bounds even when the machine has more harts than
// the pool.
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
