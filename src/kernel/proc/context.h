#pragma once

// Callee-saved register context swapped by `sched::switch_context()`
// (sched/switch.S). Isolated in its own minimal header so `sched/switch.h`
// carries no dependency on `Thread`, `Process`, or locking primitives.

#include <cstddef>
#include <cstdint>

namespace proc {

// Switch context: return address, kernel stack pointer, and callee-saved
// integer registers. A resumed thread continues after its call to
// `sched::switch_context()`; a new thread enters its trampoline. Trap entry
// separately preserves interrupted register state on the kernel stack.
//
// Layout is pinned by the static_asserts below and must stay in sync with
// `sched/switch.S`. Do not reorder fields.
struct kernel_context {
    uint64_t ra;     // offset 0:  return address
    uint64_t sp;     // offset 8:  kernel stack pointer
    uint64_t s[12];  // offset 16: s0..s11 (s[i] at 16 + i * 8)
};

static_assert(offsetof(kernel_context, ra) == 0);
static_assert(offsetof(kernel_context, sp) == 8);
static_assert(offsetof(kernel_context, s) == 16);
static_assert(sizeof(kernel_context) == 8 * 14);

}  // namespace proc
