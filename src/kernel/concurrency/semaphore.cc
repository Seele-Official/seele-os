#include "concurrency/semaphore.h"

#include <limits>

#include "hart.h"
#include "panic.h"
#include "riscv.h"
#include "concurrency/intr_guard.h"
#include "concurrency/lock_guard.h"
#include "sched/schedule.h"

void Semaphore::acquire() noexcept {
    const bool acquired = acquire_impl(sched::SleepMode::Uninterruptible);
    SEELE_ASSERT(acquired, "semaphore: uninterruptible acquire() failed");
}

bool Semaphore::acquire_killable() noexcept {
    return acquire_impl(sched::SleepMode::Killable);
}

bool Semaphore::acquire_interruptible() noexcept {
    return acquire_impl(sched::SleepMode::Interruptible);
}

bool Semaphore::acquire_impl(sched::SleepMode mode) noexcept {
    const cpu* hart = mycpu();
    SEELE_ASSERT(hart->current != nullptr, "semaphore: acquire() without a current thread");
    SEELE_ASSERT(hart->current != hart->idle, "semaphore: acquire() from the idle thread");
    SEELE_ASSERT(hart->interrupt_depth == 0, "semaphore: acquire() while holding a spinlock");
    SEELE_ASSERT(riscv::is_intr_on(), "semaphore: acquire() with interrupts disabled");

    proc::Thread* const self = hart->current;
    WaitQueue::waiter entry{};

    // Disable local interrupts before taking m_lock so unlocking m_lock leaves
    // SIE = 0 through sched::sleep(). Keep IntrGuard alive until finish_wait()
    // under m_lock completes so the stack waiter outlives all accesses.
    IntrGuard intr_guard{};
    {
        LockGuard guard{m_lock};
        if(m_count > 0) {
            SEELE_DASSERT(m_waiters.empty(), "semaphore: waiters present with positive count");
            --m_count;
            return true;
        }
        if(!m_waiters.prepare_wait(entry, mode)) {
            return false;
        }
    }

    sched::sleep();

    LockGuard guard{m_lock};
    const bool handed_off = m_waiters.finish_wait(entry);
    if(handed_off) {
        if(mode != sched::SleepMode::Uninterruptible &&
           self->has_pending_interrupt(mode, std::memory_order_acquire)) {
            // Strategy 2b: return the concurrently handed-off permit so an
            // interrupted waiter neither consumes nor leaks it.
            release_locked();
            return false;
        }
        return true;
    }

    SEELE_ASSERT(mode != sched::SleepMode::Uninterruptible,
                 "semaphore: uninterruptible wait returned without handoff");
    SEELE_ASSERT(self->has_pending_interrupt(mode, std::memory_order_acquire),
                 "semaphore: interrupted wait returned without pending interrupt");
    return false;
}

bool Semaphore::try_acquire() noexcept {
    LockGuard guard{m_lock};
    if(m_count == 0) {
        return false;
    }
    SEELE_DASSERT(m_waiters.empty(), "semaphore: waiters present with positive count");
    --m_count;
    return true;
}

void Semaphore::release_locked() noexcept {
    if(!m_waiters.wake_one()) {
        SEELE_ASSERT(m_count < std::numeric_limits<uint64_t>::max(),
                     "semaphore: permit count overflow");
        ++m_count;
    } else {
        SEELE_ASSERT(m_count == 0, "semaphore: waiters present with positive count");
    }
}

void Semaphore::release() noexcept {
    LockGuard guard{m_lock};
    release_locked();
}
