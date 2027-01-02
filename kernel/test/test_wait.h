#pragma once

// Deadline and cooperative-yield waiting helpers shared across kernel tests.

#include <cstdint>

#include "arch/riscv.h"
#include "arch/timer.h"
#include "concurrency/intr_guard.h"
#include "sched/schedule.h"

namespace ktest {

// Compute a `time` CSR deadline `seconds` from now, falling back to the QEMU
// 10 MHz timebase if `timer::frequency()` is not initialized.
[[nodiscard]] inline uint64_t deadline_after_seconds(uint64_t seconds) noexcept {
    const uint64_t hz = timer::frequency() != 0 ? timer::frequency() : 10'000'000ull;
    return riscv::csrr(riscv::registers::time) + hz * seconds;
}

// Poll `predicate()` until it returns true or `timeout_seconds` elapses,
// yielding the current hart between iterations.
template <typename Pred>
[[nodiscard]] bool wait_with_yield(Pred&& predicate, uint64_t timeout_seconds = 2) noexcept {
    const uint64_t deadline = deadline_after_seconds(timeout_seconds);
    while(!predicate()) {
        if(riscv::csrr(riscv::registers::time) >= deadline) {
            return false;
        }
        {
            IntrGuard intr_guard{};
            sched::yield();
        }
    }
    return true;
}

}  // namespace ktest
