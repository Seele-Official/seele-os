#include "concurrency/spinlock.h"

#include <atomic>
#include <cstdint>

#include "arch/hart.h"
#include "arch/riscv.h"
#include "diag/panic.h"

namespace {

// Interrupt-disable bookkeeping for one hart.
//
// `depth` counts how many spinlocks the hart holds, and
// `interrupts_were_enabled` remembers sstatus.SIE from before the outermost
// lock(), so that only the outermost unlock() has to restore it.
struct irq_nesting {
    uint32_t depth = 0;
    bool interrupts_were_enabled = false;
};

constinit PerHart<irq_nesting> g_irq_nesting{};

// Disable interrupts, remembering whether they were on. Only the outermost
// push_off() captures the state, so nested critical sections keep them off.
// intr_save() reads and clears SIE in one CSR instruction, so no trap can run
// between the capture and the disable.
void push_off() noexcept {
    const bool interrupts_were_on = riscv::intr_save();
    irq_nesting& nesting = g_irq_nesting.local();
    if(nesting.depth == 0) {
        nesting.interrupts_were_enabled = interrupts_were_on;
    }

    ++nesting.depth;
}

// Undo one push_off(), restoring the interrupt state the outermost lock found
// only when this hart holds no other lock. An underflow means unlock() ran
// without a matching lock(); the hart's interrupt bookkeeping is already
// inconsistent, so report it instead of wrapping around.
void pop_off() noexcept {
    SEELE_ASSERT(!riscv::is_intr_on(), "spinlock: unlock with interrupts enabled");
    irq_nesting& nesting = g_irq_nesting.local();
    SEELE_ASSERT(nesting.depth > 0);
    --nesting.depth;
    if(nesting.depth == 0) {
        riscv::intr_restore(nesting.interrupts_were_enabled);
    }
}

}  // namespace

uint32_t Spinlock::held_depth() noexcept {
    return g_irq_nesting.local().depth;
}

void Spinlock::lock() noexcept {
    const uint64_t self = cpuid();
    SEELE_ASSERT(m_owner.load(std::memory_order_relaxed) != self,
                 "spinlock {:#018x}: recursive lock",
                 reinterpret_cast<uintptr_t>(this));

    push_off();

    while(true) {
        // Test-and-test-and-set: spin with relaxed loads while another hart
        // owns the lock so contended harts keep the cache line shared instead
        // of bouncing it in modified state on every iteration.
        while(m_owner.load(std::memory_order_relaxed) != NO_OWNER) {}

        uint64_t expected = NO_OWNER;
        if(m_owner.compare_exchange_weak(expected,
                                         self,
                                         std::memory_order_acquire,
                                         std::memory_order_relaxed)) {
            return;
        }
    }
}

void Spinlock::unlock() noexcept {
    SEELE_ASSERT(m_owner.load(std::memory_order_relaxed) == cpuid(),
                 "spinlock {:#018x}: unlock by a hart that does not own it",
                 reinterpret_cast<uintptr_t>(this));
    m_owner.store(NO_OWNER, std::memory_order_release);
    pop_off();
}
