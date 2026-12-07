#pragma once

// Externally synchronized FIFO wait queue for blocking synchronization
// primitives (Semaphore, Mutex, Condvar, drivers).
//
// Waiters are stack-allocated intrusive nodes owned by the blocking thread's
// kernel stack frame across sched::sleep(): zero heap allocation, no OOM path,
// and WaitQueue is trivially destructible (safe in static storage).
//
// WaitQueue carries no internal lock. The enclosing primitive's Spinlock must
// protect both its condition state and its WaitQueue so condition checking and
// enqueueing are atomic. Wakers must unlink waiters (pop_one / wake_one /
// wake_all) and call sched::wake() WHILE holding that lock (`Primitive::m_lock
// -> cpu::lock`, where `cpu::lock` is a strict leaf lock). Waiters must
// re-acquire that lock after sched::sleep() and call finish_wait() before
// unwinding the stack frame holding `waiter`, preventing stack-waiter UAF,
// Thread* UAF under concurrent interruption, and premature destruction of
// stack-allocated primitives.

#include <cstddef>
#include <type_traits>

#include "sched/sleep_mode.h"
#include "util/list.h"

namespace proc {
class Thread;
}

class WaitQueue {
public:
    // Stack-allocated intrusive link representing one blocked thread.
    struct waiter {
        waiter* next = nullptr;
        waiter* prev = nullptr;
        proc::Thread* thread = nullptr;
        bool woken = false;
    };

    static_assert(intrusive_node<waiter>,
                  "WaitQueue::waiter must satisfy IntrusiveList's link contract");

    constexpr WaitQueue() noexcept = default;
    ~WaitQueue() noexcept = default;

    WaitQueue(const WaitQueue&) = delete;
    WaitQueue& operator= (const WaitQueue&) = delete;
    WaitQueue(WaitQueue&&) = delete;
    WaitQueue& operator= (WaitQueue&&) = delete;

    [[nodiscard]] bool empty() const noexcept {
        return m_waiters.empty();
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return m_waiters.size();
    }

    // Transition the current thread to ThreadState::Blocking (uninterruptible)
    // via sched::prepare_sleep() and append `entry` to the tail of this queue.
    //
    // Preconditions:
    // - Caller holds the external Spinlock protecting this WaitQueue and has
    //   already masked local interrupts outside that lock so SIE stays 0 after
    //   unlocking through sched::sleep().
    // - Current thread is a non-idle thread in ThreadState::Running.
    // - `entry` is unlinked and remains alive on the current thread's stack
    //   until after finish_wait(entry) returns under the external Spinlock.
    void prepare_wait(waiter& entry) noexcept;

    // Interruptibility-aware variant of prepare_wait(). Returns false without
    // enqueuing `entry` if `mode` is Killable/Interruptible and a matching
    // interrupt is already pending.
    [[nodiscard]] bool prepare_wait(waiter& entry, sched::SleepMode mode) noexcept;

    // Unlink the oldest waiter, mark `entry.woken = true`, and return its
    // thread, or nullptr if empty. Caller holds the external Spinlock
    // protecting this WaitQueue and MUST call sched::wake() on the returned
    // thread before releasing that lock.
    [[nodiscard]] proc::Thread* pop_one() noexcept;

    // Unlink the oldest waiter, mark `entry.woken = true`, and wake it via
    // sched::wake() while holding the external Spinlock. Returns true if a
    // waiter was woken, false if the queue was empty.
    bool wake_one() noexcept;

    // Unlink every waiter, mark each `entry.woken = true`, and wake its thread
    // via sched::wake() while holding the external Spinlock.
    void wake_all() noexcept;

    // Complete waiting after sched::sleep() returns. Caller MUST hold the
    // external Spinlock protecting this WaitQueue.
    //
    // Returns true if a waker unlinked `entry` (`entry.woken == true`);
    // otherwise unlinks `entry` from this queue (interrupted wakeup) and
    // returns false.
    [[nodiscard]] bool finish_wait(waiter& entry) noexcept;

private:
    IntrusiveList<waiter> m_waiters{};
};

static_assert(std::is_trivially_destructible_v<WaitQueue>,
              "WaitQueue must be trivially destructible for static storage");
