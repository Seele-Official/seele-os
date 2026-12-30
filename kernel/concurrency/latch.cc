#include "concurrency/latch.h"

#include <atomic>
#include <cstdint>
#include <source_location>

#include "diag/panic.h"
#include "proc/thread.h"
#include "sched/schedule.h"
#include "util/lock_guard.h"

namespace {

[[nodiscard]] bool
    complete_latch_wait(const proc::Thread& self,
                        uint64_t count,
                        sched::SleepMode mode,
                        bool completed,
                        std::source_location location = std::source_location::current()) noexcept {
    if(completed) {
        SEELE_ASSERT_AT(location, count == 0, "latch: woken waiter observed non-zero count");
        return true;
    }

    SEELE_ASSERT_AT(location,
                    mode != sched::SleepMode::Uninterruptible,
                    "latch: uninterruptible wait returned before completion");
    SEELE_ASSERT_AT(location,
                    self.has_pending_interrupt(mode, std::memory_order_acquire),
                    "latch: interrupted wait returned without pending interrupt");
    return false;
}

}  // namespace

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
    const proc::Thread* const self = sched::current();
    bool ready = false;

    m_waiters.wait(
        m_lock,
        mode,
        [&]() noexcept {
            if(m_count == 0) {
                SEELE_DASSERT(m_waiters.empty(), "latch: waiters present when count is zero");
                ready = true;
                return false;
            }
            return true;
        },
        [&](bool completed) noexcept {
            ready = complete_latch_wait(*self, m_count, mode, completed);
        });

    return ready;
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
    const proc::Thread* const self = sched::current();
    bool ready = false;

    m_waiters.wait(
        m_lock,
        mode,
        [&]() noexcept {
            SEELE_ASSERT(n <= m_count,
                         "latch: arrive_and_wait({}) exceeds remaining count {}",
                         n,
                         m_count);
            m_count -= n;
            if(m_count == 0) {
                m_waiters.wake_all();
                ready = true;
                return false;
            }
            return true;
        },
        [&](bool completed) noexcept {
            ready = complete_latch_wait(*self, m_count, mode, completed);
        });

    return ready;
}
