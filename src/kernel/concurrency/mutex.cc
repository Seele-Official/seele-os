#include "concurrency/mutex.h"

#include <atomic>
#include <cstdint>

#include "panic.h"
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
    proc::Thread* const self = sched::current();
    bool acquired = false;

    const auto status = m_waiters.wait(
        m_lock,
        mode,
        [&]() noexcept {
            SEELE_ASSERT(m_owner != self,
                         "mutex {:#018x}: recursive lock",
                         reinterpret_cast<uintptr_t>(this));
            if(m_owner == nullptr) {
                SEELE_DASSERT(m_waiters.empty(), "mutex: waiters present while unlocked");
                m_owner = self;
                acquired = true;
                return false;
            }
            return true;
        },
        [&](bool handed_off) noexcept {
            if(handed_off) {
                SEELE_ASSERT(m_owner == self, "mutex: woken waiter does not own mutex");
                if(mode != sched::SleepMode::Uninterruptible &&
                   self->has_pending_interrupt(mode, std::memory_order_acquire)) {
                    // Strategy 2b: return the concurrently handed-off ownership rather
                    // than forcing an interrupted thread through the critical section.
                    handoff_or_unlock_locked();
                    acquired = false;
                    return;
                }
                acquired = true;
                return;
            }

            SEELE_ASSERT(mode != sched::SleepMode::Uninterruptible,
                         "mutex: uninterruptible wait returned without handoff");
            SEELE_ASSERT(self->has_pending_interrupt(mode, std::memory_order_acquire),
                         "mutex: interrupted wait returned without pending interrupt");
            acquired = false;
        });

    if(status == WaitQueue::WaitStatus::PreInterrupted) {
        return false;
    }
    return acquired;
}

bool Mutex::try_lock() noexcept {
    LockGuard guard{m_lock};
    proc::Thread* const self = sched::current();
    SEELE_ASSERT(self != nullptr, "mutex: try_lock() without a current thread");
    SEELE_ASSERT(!sched::is_idle(), "mutex: try_lock() from the idle thread");
    if(m_owner != nullptr) {
        return false;
    }
    SEELE_DASSERT(m_waiters.empty(), "mutex: waiters present while unlocked");
    m_owner = self;
    return true;
}

void Mutex::handoff_or_unlock_locked() noexcept {
    proc::Thread* const woken = m_waiters.pop_one();
    // Transfer ownership directly to the oldest waiter (or clear m_owner
    // when the queue is empty) and wake it under m_lock (`m_lock -> RunQueue::m_lock`).
    m_owner = woken;
    if(woken != nullptr) {
        sched::wake(woken);
    }
}

void Mutex::unlock() noexcept {
    LockGuard guard{m_lock};
    const proc::Thread* const self = sched::current();
    SEELE_ASSERT(m_owner != nullptr && m_owner == self,
                 "mutex {:#018x}: unlock by a thread that does not own it",
                 reinterpret_cast<uintptr_t>(this));

    handoff_or_unlock_locked();
}
