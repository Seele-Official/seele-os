#include "arch/timer.h"

#include "arch/riscv.h"
#include "arch/sbi/sbi.h"
#include "diag/panic.h"

namespace timer {

namespace {

// Written once on the boot hart during init(), before secondaries are started
// via SBI HSM `hart_start()`.
bool g_using_sstc = false;

}  // namespace

void init(bool has_sstc) noexcept {
    g_using_sstc = has_sstc;
    if(!has_sstc) {
        SEELE_ASSERT(sbi::base::probe_extension(sbi::eid::TIME),
                     "timer: neither Sstc nor SBI TIME extension is available");
    }
}

bool using_sstc() noexcept {
    return g_using_sstc;
}

void arm_next(uint64_t ticks) noexcept {
    const uint64_t deadline = riscv::csrr(riscv::registers::time) + ticks;
    if(g_using_sstc) {
        riscv::csrw(riscv::registers::stimecmp, deadline);
    } else {
        (void)sbi::time::set_timer(deadline);
    }
}

}  // namespace timer
