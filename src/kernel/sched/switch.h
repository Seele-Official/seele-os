#pragma once

#include "proc/context.h"

// Low-level callee-saved context switch (defined in sched/switch.S).
//
// Pure register/stack handoff decoupled from `Thread` and `Process`: callers
// (`sched/schedule.cc`) perform any required address-space (`satp`) switch in
// C++ before invoking `switch_context()`.
namespace sched {

// Save callee-saved register state (ra, sp, s0-s11) into `from` and restore
// from `to`. Does not touch `satp`, `gp`, or `tp` (which holds this hart's
// dense cpuid).
//
// Callers must run with local interrupts disabled (`SIE == 0`) and hold no
// spinlocks.
extern "C" void switch_context(proc::kernel_context* from, const proc::kernel_context* to);

}  // namespace sched
