#include "concurrency/mutex.h"

#include <cstdint>

#include "hart.h"
#include "panic.h"
#include "riscv.h"
#include "concurrency/intr_guard.h"
#include "concurrency/lock_guard.h"
#include "sched/schedule.h"

void Mutex::lock() noexcept {
    const bool acquired = lock_impl(sched::SleepMode::Uninterruptible);
    SEELE_ASSERT(acquired, "mutex: uninterruptible lock() failed");
}

bool Mutex::lock_killable() noexcept {
    return lock_impl(sched::SleepMode::Killable);
}

bool Mutex::lock_interruptible() noexcept {
    return lock_impl(sched::SleepMode::Interruptible);
}

bool Mutex::lock_impl(sched::SleepMode mode) noexcept {
    const cpu* hart = mycpu();
    SEELE_ASSERT(hart->current != nullptr, "mutex: lock() without a current thread");
    SEELE_ASSERT(hart->current != hart->idle, "mutex: lock() from the idle thread");
    SEELE_ASSERT(hart->interrupt_depth == 0, "mutex: lock() while holding a spinlock");
    SEELE_ASSERT(riscv::is_intr_on(), "mutex: lock() with interrupts disabled");

    proc::Thread* const self = hart->current;
    WaitQueue::waiter entry{};

    // Disable local interrupts before taking m_lock so unlocking m_lock leaves
    // SIE = 0 through sched::sleep(). Keep IntrGuard alive until finish_wait()
    // under m_lock completes so the stack waiter outlives all accesses.
    IntrGuard intr_guard{};
    {
        LockGuard guard{m_lock};
        SEELE_ASSERT(m_owner != self,
                     "mutex {:#018x}: recursive lock",
                     reinterpret_cast<uintptr_t>(this));
        if(m_owner == nullptr) {
            SEELE_DASSERT(m_waiters.empty(), "mutex: waiters present while unlocked");
            m_owner = self;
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
        SEELE_ASSERT(m_owner == self, "mutex: woken waiter does not own mutex");
        if(mode != sched::SleepMode::Uninterruptible &&
           self->has_pending_interrupt(mode, std::memory_order_acquire)) {
            // Strategy 2b: return the concurrently handed-off ownership rather
            // than forcing an interrupted thread through the critical section.
            handoff_or_unlock_locked();
            return false;
        }
        return true;
    }

    SEELE_ASSERT(mode != sched::SleepMode::Uninterruptible,
                 "mutex: uninterruptible wait returned without handoff");
    SEELE_ASSERT(self->has_pending_interrupt(mode, std::memory_order_acquire),
                 "mutex: interrupted wait returned without pending interrupt");
    return false;
}

bool Mutex::try_lock() noexcept {
    LockGuard guard{m_lock};
    const cpu* hart = mycpu();
    SEELE_ASSERT(hart->current != nullptr, "mutex: try_lock() without a current thread");
    SEELE_ASSERT(hart->current != hart->idle, "mutex: try_lock() from the idle thread");
    if(m_owner != nullptr) {
        return false;
    }
    SEELE_DASSERT(m_waiters.empty(), "mutex: waiters present while unlocked");
    m_owner = hart->current;
    return true;
}

void Mutex::handoff_or_unlock_locked() noexcept {
    proc::Thread* const woken = m_waiters.pop_one();
    // Transfer ownership directly to the oldest waiter (or clear m_owner
    // when the queue is empty) and wake it under m_lock (`m_lock -> cpu->lock`).
    m_owner = woken;
    if(woken != nullptr) {
        sched::wake(woken);
    }
}

void Mutex::unlock() noexcept {
    LockGuard guard{m_lock};
    const cpu* hart = mycpu();
    SEELE_ASSERT(hart->current != nullptr, "mutex: unlock() without a current thread");
    SEELE_ASSERT(hart->current != hart->idle, "mutex: unlock() from the idle thread");
    SEELE_ASSERT(m_owner == hart->current,
                 "mutex {:#018x}: unlock by a thread that does not own it",
                 reinterpret_cast<uintptr_t>(this));

    handoff_or_unlock_locked();
}
