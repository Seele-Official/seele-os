#include "arch/timer.h"

#include <cstdint>

#include "arch/riscv.h"
#include "arch/sbi/sbi.h"
#include "diag/panic.h"

namespace timer {

namespace {

// Written once on the boot hart during init(), before secondaries are started
// via SBI HSM `hart_start()`.
bool g_initialized = false;
bool g_using_sstc = false;
uint64_t g_frequency = 0;

}  // namespace

void init(bool has_sstc, uint64_t timebase_frequency) noexcept {
    SEELE_DASSERT(!g_initialized, "timer: init() called more than once");
    g_using_sstc = has_sstc;
    g_frequency = timebase_frequency;
    if(!has_sstc) {
        SEELE_ASSERT(sbi::base::probe_extension(sbi::eid::TIME),
                     "timer: neither Sstc nor SBI TIME extension is available");
    }
    g_initialized = true;
}

bool using_sstc() noexcept {
    SEELE_DASSERT(g_initialized, "timer: using_sstc() called before init()");
    return g_using_sstc;
}

uint64_t frequency() noexcept {
    SEELE_DASSERT(g_initialized, "timer: frequency() called before init()");
    return g_frequency;
}

void arm_next(uint64_t ticks) noexcept {
    SEELE_DASSERT(g_initialized, "timer: arm_next() called before init()");
    const uint64_t deadline = riscv::csrr(riscv::registers::time) + ticks;
    if(g_using_sstc) {
        riscv::csrw(riscv::registers::stimecmp, deadline);
    } else {
        (void)sbi::time::set_timer(deadline);
    }
}

}  // namespace timer
