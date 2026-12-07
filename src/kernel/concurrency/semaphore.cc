#include "concurrency/semaphore.h"

#include <atomic>
#include <limits>

#include "panic.h"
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
    const proc::Thread* const self = sched::current();
    bool acquired = false;

    const auto status = m_waiters.wait(
        m_lock,
        mode,
        [&]() noexcept {
            if(m_count > 0) {
                SEELE_DASSERT(m_waiters.empty(), "semaphore: waiters present with positive count");
                --m_count;
                acquired = true;
                return false;
            }
            return true;
        },
        [&](bool handed_off) noexcept {
            if(handed_off) {
                if(mode != sched::SleepMode::Uninterruptible &&
                   self->has_pending_interrupt(mode, std::memory_order_acquire)) {
                    // Strategy 2b: return the concurrently handed-off permit so an
                    // interrupted waiter neither consumes nor leaks it.
                    release_locked();
                    acquired = false;
                    return;
                }
                acquired = true;
                return;
            }

            SEELE_ASSERT(mode != sched::SleepMode::Uninterruptible,
                         "semaphore: uninterruptible wait returned without handoff");
            SEELE_ASSERT(self->has_pending_interrupt(mode, std::memory_order_acquire),
                         "semaphore: interrupted wait returned without pending interrupt");
            acquired = false;
        });

    if(status == WaitQueue::WaitStatus::PreInterrupted) {
        return false;
    }
    return acquired;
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
