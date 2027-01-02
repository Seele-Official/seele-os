#include "arch/hart.h"

#include <atomic>

#include "arch/riscv.h"
#include "arch/sbi/sbi.h"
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
constinit PerHart<std::atomic<bool>> g_initialized{};

}  // namespace

uint64_t cpuid() noexcept {
    return riscv::read(tp);
}

namespace hart {

void init(uint64_t hardware_hartid) noexcept {
    SEELE_ASSERT(!riscv::is_intr_on(), "hart::init() with interrupts enabled");
    SEELE_DASSERT(!g_initialized.local().load(std::memory_order_relaxed),
                  "hart::init() called more than once on cpuid {}",
                  cpuid());
    g_hartids.local() = hardware_hartid;
    g_initialized.local().store(true, std::memory_order_release);
}

uint64_t hartid() noexcept {
    SEELE_DASSERT(g_initialized.local().load(std::memory_order_relaxed),
                  "hart::hartid() called before init() on cpuid {}",
                  cpuid());
    return g_hartids.local();
}

void send_ipi(uint64_t target_cpuid) noexcept {
    SEELE_DASSERT(g_initialized.at(target_cpuid).load(std::memory_order_acquire),
                  "hart::send_ipi() targeting uninitialized cpuid {}",
                  target_cpuid);
    const uint64_t target_hartid = g_hartids.at(target_cpuid);
    const sbi::Result<void> res = sbi::ipi::send(1ULL, target_hartid);
    SEELE_ASSERT(res.has_value(),
                 "hart: sbi::ipi::send failed for cpuid {} hartid {} (err={})",
                 target_cpuid,
                 target_hartid,
                 res.error());
}

}  // namespace hart
