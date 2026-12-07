#include "concurrency/latch.h"

#include <cstdint>

#include "hart.h"
#include "panic.h"
#include "riscv.h"
#include "concurrency/intr_guard.h"
#include "concurrency/lock_guard.h"
#include "sched/schedule.h"

void Latch::count_down(uint64_t n) noexcept {
    if(n == 0) {
        return;
    }

    LockGuard guard{m_lock};
    SEELE_ASSERT(n <= m_count, "latch: count_down({}) exceeds remaining count {}", n, m_count);
    m_count -= n;
    if(m_count == 0) {
        m_waiters.wake_all();
    }
}

bool Latch::try_wait() noexcept {
    LockGuard guard{m_lock};
    return m_count == 0;
}

void Latch::wait() noexcept {
    const bool ready = wait_impl(sched::SleepMode::Uninterruptible);
    SEELE_ASSERT(ready, "latch: uninterruptible wait() failed");
}

bool Latch::wait_killable() noexcept {
    return wait_impl(sched::SleepMode::Killable);
}

bool Latch::wait_interruptible() noexcept {
    return wait_impl(sched::SleepMode::Interruptible);
}

bool Latch::wait_impl(sched::SleepMode mode) noexcept {
    const cpu* hart = mycpu();
    SEELE_ASSERT(hart->current != nullptr, "latch: wait() without a current thread");
    SEELE_ASSERT(hart->current != hart->idle, "latch: wait() from the idle thread");
    SEELE_ASSERT(hart->interrupt_depth == 0, "latch: wait() while holding a spinlock");
    SEELE_ASSERT(riscv::is_intr_on(), "latch: wait() with interrupts disabled");

    proc::Thread* const self = hart->current;
    WaitQueue::waiter entry{};

    // Mask local interrupts before taking m_lock so releasing m_lock keeps
    // SIE = 0 through sched::sleep(), and hold IntrGuard across finish_wait().
    IntrGuard intr_guard{};
    {
        LockGuard guard{m_lock};
        if(m_count == 0) {
            SEELE_DASSERT(m_waiters.empty(), "latch: waiters present when count is zero");
            return true;
        }
        if(!m_waiters.prepare_wait(entry, mode)) {
            return false;
        }
    }

    sched::sleep();

    LockGuard guard{m_lock};
    const bool completed = m_waiters.finish_wait(entry);
    if(completed) {
        SEELE_ASSERT(m_count == 0, "latch: woken waiter observed non-zero count");
        return true;
    }

    SEELE_ASSERT(mode != sched::SleepMode::Uninterruptible,
                 "latch: uninterruptible wait returned before completion");
    SEELE_ASSERT(self->has_pending_interrupt(mode, std::memory_order_acquire),
                 "latch: interrupted wait returned without pending interrupt");
    return false;
}

void Latch::arrive_and_wait(uint64_t n) noexcept {
    const bool ready = arrive_and_wait_impl(n, sched::SleepMode::Uninterruptible);
    SEELE_ASSERT(ready, "latch: uninterruptible arrive_and_wait() failed");
}

bool Latch::arrive_and_wait_killable(uint64_t n) noexcept {
    return arrive_and_wait_impl(n, sched::SleepMode::Killable);
}

bool Latch::arrive_and_wait_interruptible(uint64_t n) noexcept {
    return arrive_and_wait_impl(n, sched::SleepMode::Interruptible);
}

bool Latch::arrive_and_wait_impl(uint64_t n, sched::SleepMode mode) noexcept {
    const cpu* hart = mycpu();
    SEELE_ASSERT(hart->current != nullptr, "latch: arrive_and_wait() without a current thread");
    SEELE_ASSERT(hart->current != hart->idle, "latch: arrive_and_wait() from the idle thread");
    SEELE_ASSERT(hart->interrupt_depth == 0, "latch: arrive_and_wait() while holding a spinlock");
    SEELE_ASSERT(riscv::is_intr_on(), "latch: arrive_and_wait() with interrupts disabled");

    proc::Thread* const self = hart->current;
    WaitQueue::waiter entry{};

    IntrGuard intr_guard{};
    {
        LockGuard guard{m_lock};
        SEELE_ASSERT(n <= m_count,
                     "latch: arrive_and_wait({}) exceeds remaining count {}",
                     n,
                     m_count);
        m_count -= n;
        if(m_count == 0) {
            m_waiters.wake_all();
            return true;
        }
        if(!m_waiters.prepare_wait(entry, mode)) {
            return false;
        }
    }

    sched::sleep();

    LockGuard guard{m_lock};
    const bool completed = m_waiters.finish_wait(entry);
    if(completed) {
        SEELE_ASSERT(m_count == 0, "latch: woken waiter observed non-zero count");
        return true;
    }

    SEELE_ASSERT(mode != sched::SleepMode::Uninterruptible,
                 "latch: uninterruptible arrive_and_wait returned before completion");
    SEELE_ASSERT(self->has_pending_interrupt(mode, std::memory_order_acquire),
                 "latch: interrupted arrive_and_wait returned without pending interrupt");
    return false;
}
