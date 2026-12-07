#pragma once

// Hardware-independent per-hart scheduler state machine (`RunQueue`).
//
// Operates strictly on `this` and explicit thread/hart-id arguments without
// touching global per-hart tables, CSRs, page tables, or assembly context
// switches, so the core transition logic can be unit-tested on the host under
// GoogleTest + ASan/UBSan and wrapped by a thin hardware shell in
// `sched/schedule.cc`.

#include <atomic>
#include <concepts>
#include <cstdint>
#include <type_traits>

#include "panic.h"
#include "concurrency/lock_guard.h"
#include "sched/sleep_mode.h"
#include "sched/thread_state.h"
#include "util/list.h"

namespace sched {

template <typename LockT>
concept basic_lockable = requires(LockT& lock) {
    lock.lock();
    lock.unlock();
};

template <typename ThreadT>
concept schedulable_thread = requires(ThreadT& thread,
                                      const ThreadT& cthread,
                                      ThreadState state,
                                      uint64_t hart_id,
                                      SleepMode mode,
                                      uint32_t bits,
                                      std::memory_order order) {
    typename ThreadT::SchedList;
    { cthread.state(order) } -> std::same_as<ThreadState>;
    thread.set_state(state, order);
    { cthread.bound_hart(order) } -> std::same_as<uint64_t>;
    thread.bind_hart(hart_id, order);
    { cthread.has_pending_interrupt(mode, order) } -> std::same_as<bool>;
    thread.set_interrupt_flag(bits, order);
};

template <schedulable_thread ThreadT, basic_lockable LockT>
class RunQueue {
    static_assert(std::is_trivially_destructible_v<LockT>,
                  "RunQueue requires a trivially destructible lock for static storage");

public:
    // Context-switch pair produced by a scheduler transition. Evaluates to
    // false when no switch is needed (no ready candidate or early wake).
    struct switch_plan {
        ThreadT* from = nullptr;
        ThreadT* to = nullptr;

        [[nodiscard]] constexpr explicit operator bool() const noexcept {
            return to != nullptr;
        }
    };

    constexpr RunQueue() noexcept = default;
    ~RunQueue() noexcept = default;

    RunQueue(const RunQueue&) = delete;
    RunQueue& operator= (const RunQueue&) = delete;
    RunQueue(RunQueue&&) = delete;
    RunQueue& operator= (RunQueue&&) = delete;

    // Install `idle_thread` as this hart's fallback and initial `current`
    // thread. Preserves any threads already pushed to `ready` during boot.
    void bind_idle(ThreadT& idle_thread, uint64_t cpu_id) noexcept {
        SEELE_ASSERT(cpu_id != UNBOUND_HART, "sched: invalid hart id for idle thread");
        SEELE_ASSERT(m_idle == nullptr && m_current == nullptr,
                     "sched: hart idle thread already bound");
        SEELE_ASSERT(idle_thread.state(std::memory_order_acquire) == ThreadState::Created,
                     "sched: idle thread is not newly created (state={})",
                     thread_state_name(idle_thread.state(std::memory_order_relaxed)));
        SEELE_ASSERT(idle_thread.bound_hart(std::memory_order_acquire) == UNBOUND_HART,
                     "sched: idle thread is already bound to a hart");

        idle_thread.bind_hart(cpu_id, std::memory_order_relaxed);
        idle_thread.set_state(ThreadState::Running, std::memory_order_release);
        m_idle = &idle_thread;
        m_current = &idle_thread;
    }

    [[nodiscard]] ThreadT* current() const noexcept {
        return m_current;
    }

    [[nodiscard]] bool is_idle(const ThreadT& thread) const noexcept {
        return &thread == m_idle;
    }

    // Bind a newly created thread to `cpu_id` and append it to the ready queue.
    void enqueue(ThreadT& thread, uint64_t cpu_id) noexcept {
        SEELE_ASSERT(cpu_id != UNBOUND_HART, "sched::enqueue(): invalid hart id");

        LockGuard guard{m_lock};

        SEELE_ASSERT(&thread != m_idle, "sched::enqueue(): idle thread never enters ready");
        SEELE_ASSERT(thread.state(std::memory_order_acquire) == ThreadState::Created,
                     "sched::enqueue(): thread is not newly created (state={})",
                     thread_state_name(thread.state(std::memory_order_relaxed)));
        SEELE_ASSERT(thread.bound_hart(std::memory_order_acquire) == UNBOUND_HART,
                     "sched::enqueue(): thread is already bound to a hart");

        thread.bind_hart(cpu_id, std::memory_order_release);
        thread.set_state(ThreadState::Ready, std::memory_order_release);
        m_ready.push_back(&thread);
    }

    // Phase 1 of two-phase sleep: transition the current non-idle Running
    // thread to Blocking* (checking pending interrupts via Dekker seq_cst pair
    // for Killable/Interruptible). Returns false if a matching interrupt is
    // already pending, leaving state Running.
    [[nodiscard]] bool prepare_sleep(SleepMode mode, uint64_t expected_cpu_id) noexcept {
        ThreadT* const cur = require_current("sched::prepare_sleep()", false, expected_cpu_id);
        SEELE_ASSERT(cur->state(std::memory_order_relaxed) == ThreadState::Running,
                     "sched::prepare_sleep(): current thread is not running (state={})",
                     thread_state_name(cur->state(std::memory_order_relaxed)));

        if(mode == SleepMode::Uninterruptible) {
            cur->set_state(ThreadState::Blocking, std::memory_order_release);
            return true;
        }

        if(cur->has_pending_interrupt(mode, std::memory_order_acquire)) {
            return false;
        }

        // Dekker store-load pair with interrupt(): publish Blocking* with
        // seq_cst before re-checking pending interrupt flags with seq_cst so
        // neither side can miss the other.
        cur->set_state(to_blocking_state(mode), std::memory_order_seq_cst);
        if(cur->has_pending_interrupt(mode, std::memory_order_seq_cst)) {
            // Serialize rollback under m_lock with any concurrent interrupt()
            // that may have observed Blocking* above, preventing a delayed
            // Running store from racing with a subsequent prepare_sleep().
            LockGuard guard{m_lock};
            cur->set_state(ThreadState::Running, std::memory_order_release);
            return false;
        }

        return true;
    }

    // Phase 2 of two-phase sleep: under `m_lock`, return an empty plan if a
    // concurrent wake()/interrupt() already flipped Blocking* -> Running;
    // otherwise move `current` onto `m_sleeping` in Blocked* and pick `next`.
    [[nodiscard]] switch_plan commit_sleep(uint64_t expected_cpu_id) noexcept {
        LockGuard guard{m_lock};
        ThreadT* const cur = require_current("sched::sleep()", false, expected_cpu_id);

        const auto state = cur->state(std::memory_order_acquire);
        if(state == ThreadState::Running) {
            return {};
        }
        SEELE_ASSERT(is_blocking(state),
                     "sched::sleep() requires prepare_sleep() (state={})",
                     thread_state_name(state));

        ThreadT* const next = pick_next_locked(cur, true, "sched::sleep()");
        cur->set_state(to_blocked_state(state), std::memory_order_release);
        m_sleeping.push_back(cur);
        return {cur, next};
    }

    // Preempt or yield the current thread in favor of the next ready thread.
    // Returns an empty plan when no other thread is ready.
    [[nodiscard]] switch_plan commit_reschedule(uint64_t expected_cpu_id) noexcept {
        LockGuard guard{m_lock};
        ThreadT* const cur = require_current("sched::schedule()", true, expected_cpu_id);

        SEELE_ASSERT(cur->state(std::memory_order_acquire) == ThreadState::Running,
                     "sched::schedule(): current thread is not running (state={})",
                     thread_state_name(cur->state(std::memory_order_relaxed)));

        ThreadT* const next = pick_next_locked(cur, false, "sched::schedule()");
        if(next == nullptr) {
            return {};
        }

        cur->set_state(ThreadState::Ready, std::memory_order_release);
        if(cur != m_idle) {
            m_ready.push_back(cur);
        }
        return {cur, next};
    }

    // Retire the current non-idle thread into `m_dying`, mark it Exiting, and
    // select the next runnable thread (or `m_idle`).
    [[nodiscard]] switch_plan commit_exit(uint64_t expected_cpu_id) noexcept {
        LockGuard guard{m_lock};
        ThreadT* const cur = require_current("sched::exit_current()", false, expected_cpu_id);

        SEELE_ASSERT(cur->state(std::memory_order_acquire) == ThreadState::Running,
                     "sched::exit_current(): current thread is not running (state={})",
                     thread_state_name(cur->state(std::memory_order_relaxed)));
        SEELE_ASSERT(m_dying == nullptr,
                     "sched::exit_current(): previous dying thread was not reaped");

        cur->set_state(ThreadState::Exiting, std::memory_order_release);
        ThreadT* const next = pick_next_locked(cur, true, "sched::exit_current()");
        m_dying = cur;
        return {cur, next};
    }

    // Take and clear any exited thread awaiting reclamation after switching off
    // its stack and address space. Returns nullptr when none is pending.
    [[nodiscard]] ThreadT* take_dying() noexcept {
        ThreadT* const dead = m_dying;
        if(dead == nullptr) {
            return nullptr;
        }
        m_dying = nullptr;
        SEELE_ASSERT(dead != m_current, "sched: cannot reap current thread");
        return dead;
    }

    // Wake `thread` if it is Blocking* (flipping to Running) or Blocked*
    // (moving from `m_sleeping` to `m_ready`). Other states are a no-op.
    void wake(ThreadT& thread) noexcept {
        LockGuard guard{m_lock};
        wake_from_state_locked(thread, thread.state(std::memory_order_acquire));
    }

    // Complete an interrupt after the caller has already published the
    // interrupt bit on `thread` with seq_cst ordering.
    void complete_interrupt(ThreadT& thread, InterruptKind kind) noexcept {
        LockGuard guard{m_lock};

        const auto state = thread.state(std::memory_order_seq_cst);
        if(!matches_interrupt(state, kind)) {
            return;
        }
        wake_from_state_locked(thread, state);
    }

    // Record `kind` on `thread` and wake it if currently interruptible by `kind`.
    void interrupt(ThreadT& thread, InterruptKind kind) noexcept {
        thread.set_interrupt_flag(interrupt_bit(kind), std::memory_order_seq_cst);
        complete_interrupt(thread, kind);
    }

private:
    ThreadT* require_current(const char* caller,
                             bool allow_idle,
                             uint64_t expected_cpu_id) const noexcept {
        ThreadT* const cur = m_current;
        SEELE_ASSERT(cur != nullptr, "{}: without a current thread", caller);
        SEELE_ASSERT(allow_idle || cur != m_idle, "{}: called from the idle thread", caller);
        SEELE_ASSERT(cur->bound_hart(std::memory_order_relaxed) == expected_cpu_id,
                     "{}: current thread does not belong to this hart",
                     caller);
        return cur;
    }

    ThreadT* pick_next_locked(ThreadT* cur, bool fallback_to_idle, const char* caller) noexcept {
        ThreadT* next = m_ready.pop_front();
        if(next == nullptr) {
            if(!fallback_to_idle) {
                return nullptr;
            }
            next = m_idle;
        }
        SEELE_ASSERT(next != cur, "{}: current thread was already ready", caller);
        SEELE_ASSERT(next->state(std::memory_order_acquire) == ThreadState::Ready,
                     "{}: next thread is not ready (state={})",
                     caller,
                     thread_state_name(next->state(std::memory_order_relaxed)));

        next->set_state(ThreadState::Running, std::memory_order_release);
        m_current = next;
        return next;
    }

    void wake_from_state_locked(ThreadT& thread, ThreadState state) noexcept {
        if(is_blocking(state)) {
            thread.set_state(ThreadState::Running, std::memory_order_release);
            return;
        }

        if(is_blocked(state)) {
            m_sleeping.erase(&thread);
            thread.set_state(ThreadState::Ready, std::memory_order_release);
            m_ready.push_back(&thread);
        }
    }

    LockT m_lock{};
    ThreadT* m_idle = nullptr;
    ThreadT* m_current = nullptr;
    ThreadT* m_dying = nullptr;
    typename ThreadT::SchedList m_ready{};
    typename ThreadT::SchedList m_sleeping{};
};

}  // namespace sched
