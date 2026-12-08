#pragma once

// Externally synchronized FIFO wait queue for blocking synchronization
// primitives (Semaphore, Mutex, Latch, drivers).
//
// Waiters are stack-allocated intrusive nodes managed inside `WaitQueue::wait()`,
// remaining on the blocking thread's kernel stack frame across `sched::sleep()`
// until `finish_wait()` runs under the enclosing Spinlock: zero heap
// allocation, no OOM path, and WaitQueue is trivially destructible (safe in
// static storage).
//
// WaitQueue carries no internal lock. The enclosing primitive's Spinlock must
// protect both its condition state and its WaitQueue so condition checking and
// enqueueing are atomic. Wakers must unlink waiters (pop_one / wake_one /
// wake_all) and call sched::wake() WHILE holding that lock (`Primitive::m_lock
// -> scheduler lock`, where the per-hart scheduler lock is a strict leaf lock).

#include <cstddef>
#include <cstdint>
#include <source_location>
#include <type_traits>
#include <utility>

#include "concurrency/intr_guard.h"
#include "concurrency/lock_guard.h"
#include "concurrency/spinlock.h"
#include "sched/schedule.h"
#include "sched/sleep_mode.h"
#include "util/list.h"

namespace proc {
class Thread;
}

class WaitQueue {
private:
    // Stack-allocated intrusive link representing one blocked thread.
    struct waiter {
        waiter* next = nullptr;
        waiter* prev = nullptr;
        proc::Thread* thread = nullptr;
        bool woken = false;
    };

    static_assert(intrusive_node<waiter>,
                  "WaitQueue::waiter must satisfy IntrusiveList's link contract");

public:
    enum class WaitStatus : uint8_t {
        NoWait,          // `should_wait()` returned false; did not sleep
        PreInterrupted,  // matching interrupt already pending before parking
        Completed,       // slept (or early-woken) and `on_wake(woken)` ran under `lock`
    };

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

    // Two-phase wait protocol encapsulated behind a single scoped call.
    //
    // Under `IntrGuard` + `LockGuard{lock}`, evaluates `should_wait()`. If it
    // returns false, returns `WaitStatus::NoWait`. Otherwise prepares an
    // interruptible/uninterruptible wait (`prepare_wait()`): if already
    // interrupted, returns `WaitStatus::PreInterrupted`. Otherwise releases
    // `lock`, calls `sched::sleep(std::move(ticket))`, re-acquires `lock`,
    // unlinks/consumes the stack waiter via `finish_wait()`, and invokes
    // `on_wake(woken)` under `lock` before releasing `IntrGuard`.
    //
    // Caller must enter with local interrupts enabled and no spinlock held.
    template <typename ShouldWait, typename OnWake>
    WaitStatus wait(Spinlock& lock,
                    sched::SleepMode mode,
                    ShouldWait&& should_wait,
                    OnWake&& on_wake,
                    std::source_location location = std::source_location::current()) noexcept {
        sched::might_sleep(location);
        waiter entry{};
        IntrGuard intr_guard{};
        sched::SleepTicket ticket{};
        {
            LockGuard guard{lock};
            if(!should_wait()) {
                return WaitStatus::NoWait;
            }
            ticket = prepare_wait(entry, mode);
            if(!ticket) {
                return WaitStatus::PreInterrupted;
            }
        }

        sched::sleep(std::move(ticket));

        LockGuard guard{lock};
        const bool woken = finish_wait(entry);
        on_wake(woken);
        return WaitStatus::Completed;
    }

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

private:
    [[nodiscard]] sched::SleepTicket prepare_wait(waiter& entry, sched::SleepMode mode) noexcept;
    [[nodiscard]] bool finish_wait(waiter& entry) noexcept;

    IntrusiveList<waiter> m_waiters{};
};

static_assert(std::is_trivially_destructible_v<WaitQueue>,
              "WaitQueue must be trivially destructible for static storage");
