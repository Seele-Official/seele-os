#include "sched/schedule.h"

#include <atomic>
#include <cstdint>

#include "hart.h"
#include "panic.h"
#include "riscv.h"
#include "concurrency/lock_guard.h"
#include "concurrency/spinlock.h"
#include "mm/vm.h"
#include "proc/context.h"
#include "proc/process.h"
#include "sched/switch.h"

namespace sched {
using namespace riscv;

namespace {

using proc::ThreadState;
using proc::UNBOUND_HART;
using proc::to_blocked_state;
using proc::to_blocking_state;

[[nodiscard]] constexpr const char* thread_state_name(ThreadState state) noexcept {
    switch(state) {
        case ThreadState::Created: return "created";
        case ThreadState::Ready: return "ready";
        case ThreadState::Running: return "running";
        case ThreadState::Blocking: return "blocking";
        case ThreadState::BlockingKillable: return "blocking(killable)";
        case ThreadState::BlockingInterruptible: return "blocking(interruptible)";
        case ThreadState::Blocked: return "blocked";
        case ThreadState::BlockedKillable: return "blocked(killable)";
        case ThreadState::BlockedInterruptible: return "blocked(interruptible)";
        case ThreadState::Exiting: return "exiting";
    }
    return "unknown";
}

[[nodiscard]] constexpr uint32_t interrupt_bit(InterruptKind kind) noexcept {
    switch(kind) {
        case InterruptKind::Signal: return proc::INTERRUPT_SIGNAL;
        case InterruptKind::Kill: return proc::INTERRUPT_KILL;
    }
    return 0;
}

[[nodiscard]] constexpr bool is_blocking(ThreadState state) noexcept {
    return state == ThreadState::Blocking || state == ThreadState::BlockingKillable ||
           state == ThreadState::BlockingInterruptible;
}

[[nodiscard]] constexpr bool is_blocked(ThreadState state) noexcept {
    return state == ThreadState::Blocked || state == ThreadState::BlockedKillable ||
           state == ThreadState::BlockedInterruptible;
}

[[nodiscard]] constexpr bool matches_interrupt(ThreadState state, InterruptKind kind) noexcept {
    switch(kind) {
        case InterruptKind::Signal:
            return state == ThreadState::BlockingInterruptible ||
                   state == ThreadState::BlockedInterruptible;
        case InterruptKind::Kill:
            return state == ThreadState::BlockingKillable ||
                   state == ThreadState::BlockedKillable ||
                   state == ThreadState::BlockingInterruptible ||
                   state == ThreadState::BlockedInterruptible;
    }
    return false;
}

// Replaceable runnable-set scheduling policy for a single hart.
//
// Kept separate from `HartScheduler` so queueing order and selection rules can
// be swapped without touching thread lifecycle, two-phase blocking, or
// interrupt/exit state transitions.
class FifoPolicy {
public:
    constexpr FifoPolicy() noexcept = default;
    ~FifoPolicy() noexcept = default;

    FifoPolicy(const FifoPolicy&) = delete;
    FifoPolicy& operator= (const FifoPolicy&) = delete;
    FifoPolicy(FifoPolicy&&) = delete;
    FifoPolicy& operator= (FifoPolicy&&) = delete;

    void enqueue(proc::Thread& thread) noexcept {
        m_ready.push_back(&thread);
    }

    [[nodiscard]] proc::Thread* pick_next() noexcept {
        return m_ready.pop_front();
    }

private:
    proc::Thread::SchedList m_ready{};
};

// Per-hart scheduling model: owns lifecycle transitions, two-phase blocking,
// interruptibility, idle fallback, and deferred exit handoff while delegating
// runnable queueing/selection to `FifoPolicy`.
class HartScheduler : public PerHartSingleton<HartScheduler> {
    friend class PerHart<HartScheduler>;

public:
    struct switch_plan {
        proc::Thread* from = nullptr;
        proc::Thread* to = nullptr;

        [[nodiscard]] constexpr explicit operator bool() const noexcept {
            return to != nullptr;
        }
    };

    ~HartScheduler() noexcept = default;

    HartScheduler(const HartScheduler&) = delete;
    HartScheduler& operator= (const HartScheduler&) = delete;
    HartScheduler(HartScheduler&&) = delete;
    HartScheduler& operator= (HartScheduler&&) = delete;

    void bind_idle(proc::Thread& idle_thread) noexcept {
        SEELE_ASSERT(m_idle == nullptr && m_current == nullptr,
                     "sched: hart idle thread already bound");
        SEELE_ASSERT(idle_thread.state(std::memory_order_acquire) == ThreadState::Created,
                     "sched: idle thread is not newly created (state={})",
                     thread_state_name(idle_thread.state(std::memory_order_relaxed)));
        SEELE_ASSERT(idle_thread.bound_hart(std::memory_order_acquire) == UNBOUND_HART,
                     "sched: idle thread is already bound to a hart");

        idle_thread.bind_hart(slot_cpuid(), std::memory_order_relaxed);
        idle_thread.set_state(ThreadState::Running, std::memory_order_release);
        m_idle = &idle_thread;
        m_current = &idle_thread;
    }

    [[nodiscard]] proc::Thread* current() const noexcept {
        return m_current;
    }

    [[nodiscard]] bool is_idle(const proc::Thread& thread) const noexcept {
        return &thread == m_idle;
    }

    void enqueue(proc::Thread& thread) noexcept {
        LockGuard guard{m_lock};

        SEELE_ASSERT(&thread != m_idle, "sched::enqueue(): idle thread never enters ready");
        SEELE_ASSERT(thread.state(std::memory_order_acquire) == ThreadState::Created,
                     "sched::enqueue(): thread is not newly created (state={})",
                     thread_state_name(thread.state(std::memory_order_relaxed)));
        SEELE_ASSERT(thread.bound_hart(std::memory_order_acquire) == UNBOUND_HART,
                     "sched::enqueue(): thread is already bound to a hart");

        thread.bind_hart(slot_cpuid(), std::memory_order_release);
        thread.set_state(ThreadState::Ready, std::memory_order_release);
        m_ready.enqueue(thread);
    }

    [[nodiscard]] bool prepare_sleep(SleepMode mode) noexcept {
        proc::Thread* const cur = require_current("sched::prepare_sleep()", false);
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

    [[nodiscard]] switch_plan commit_sleep() noexcept {
        LockGuard guard{m_lock};
        proc::Thread* const cur = require_current("sched::sleep()", false);

        const auto state = cur->state(std::memory_order_acquire);
        if(state == ThreadState::Running) {
            return {};
        }
        SEELE_ASSERT(is_blocking(state),
                     "sched::sleep() requires prepare_sleep() (state={})",
                     thread_state_name(state));

        proc::Thread* const next = pick_next_locked(cur, true, "sched::sleep()");
        cur->set_state(to_blocked_state(state), std::memory_order_release);
        m_sleeping.push_back(cur);
        return {cur, next};
    }

    [[nodiscard]] switch_plan commit_reschedule() noexcept {
        LockGuard guard{m_lock};
        proc::Thread* const cur = require_current("sched::schedule()", true);

        SEELE_ASSERT(cur->state(std::memory_order_acquire) == ThreadState::Running,
                     "sched::schedule(): current thread is not running (state={})",
                     thread_state_name(cur->state(std::memory_order_relaxed)));

        proc::Thread* const next = pick_next_locked(cur, false, "sched::schedule()");
        if(next == nullptr) {
            return {};
        }

        cur->set_state(ThreadState::Ready, std::memory_order_release);
        if(cur != m_idle) {
            m_ready.enqueue(*cur);
        }
        return {cur, next};
    }

    [[nodiscard]] switch_plan commit_exit() noexcept {
        LockGuard guard{m_lock};
        proc::Thread* const cur = require_current("sched::exit_current()", false);

        SEELE_ASSERT(cur->state(std::memory_order_acquire) == ThreadState::Running,
                     "sched::exit_current(): current thread is not running (state={})",
                     thread_state_name(cur->state(std::memory_order_relaxed)));
        SEELE_ASSERT(m_dying == nullptr,
                     "sched::exit_current(): previous dying thread was not reaped");

        cur->set_state(ThreadState::Exiting, std::memory_order_release);
        proc::Thread* const next = pick_next_locked(cur, true, "sched::exit_current()");
        m_dying = cur;
        return {cur, next};
    }

    [[nodiscard]] proc::Thread* take_dying() noexcept {
        proc::Thread* const dead = m_dying;
        if(dead == nullptr) {
            return nullptr;
        }
        m_dying = nullptr;
        SEELE_ASSERT(dead != m_current, "sched: cannot reap current thread");
        return dead;
    }

    void wake(proc::Thread& thread) noexcept {
        LockGuard guard{m_lock};
        SEELE_ASSERT(thread.bound_hart(std::memory_order_relaxed) == slot_cpuid(),
                     "sched::wake(): thread does not belong to target hart");
        wake_from_state_locked(thread, thread.state(std::memory_order_acquire));
    }

    void complete_interrupt(proc::Thread& thread, InterruptKind kind) noexcept {
        LockGuard guard{m_lock};
        SEELE_ASSERT(thread.bound_hart(std::memory_order_relaxed) == slot_cpuid(),
                     "sched::interrupt(): thread does not belong to target hart");

        const auto state = thread.state(std::memory_order_seq_cst);
        if(!matches_interrupt(state, kind)) {
            return;
        }
        wake_from_state_locked(thread, state);
    }

private:
    constexpr HartScheduler() noexcept = default;

    proc::Thread* require_current(const char* caller, bool allow_idle) const noexcept {
        proc::Thread* const cur = m_current;
        SEELE_ASSERT(cur != nullptr, "{}: without a current thread", caller);
        SEELE_ASSERT(allow_idle || cur != m_idle, "{}: called from the idle thread", caller);
        SEELE_ASSERT(cur->bound_hart(std::memory_order_relaxed) == slot_cpuid(),
                     "{}: current thread does not belong to this hart",
                     caller);
        return cur;
    }

    proc::Thread* pick_next_locked(proc::Thread* cur,
                                   bool fallback_to_idle,
                                   const char* caller) noexcept {
        proc::Thread* next = m_ready.pick_next();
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

    void wake_from_state_locked(proc::Thread& thread, ThreadState state) noexcept {
        if(is_blocking(state)) {
            thread.set_state(ThreadState::Running, std::memory_order_release);
            return;
        }

        if(is_blocked(state)) {
            m_sleeping.erase(&thread);
            thread.set_state(ThreadState::Ready, std::memory_order_release);
            m_ready.enqueue(thread);
        }
    }

    Spinlock m_lock{};
    proc::Thread* m_idle = nullptr;
    proc::Thread* m_current = nullptr;
    proc::Thread* m_dying = nullptr;
    FifoPolicy m_ready{};
    proc::Thread::SchedList m_sleeping{};
};

static_assert(UNBOUND_HART >= MAX_HARTS,
              "UNBOUND_HART must not collide with any valid dense cpuid");

void require_switch_preconditions(const char* caller) noexcept {
    SEELE_ASSERT(!is_intr_on(), "{}: interruptible", caller);
    SEELE_ASSERT(Spinlock::held_depth() == 0, "{}: spinlock", caller);
}

// Switch `satp` whenever `current` and `next` belong to different processes
// and swap kernel contexts. Callers that can resume must follow up with
// `finish_switch()` on the resumed thread's stack and address space. Switching
// `satp` before `switch_context()` is safe because all shared kernel mappings
// (direct map, heap, and root-508 kernel-stack window) are identical across
// every process root page table.
void switch_to(proc::Thread& current, proc::Thread& next) noexcept {
    if(&current.process() != &next.process()) {
        const uint64_t target_satp = next.process().satp();
        SEELE_ASSERT(target_satp != 0, "sched: switching to a process with zero satp");
        vm::switch_satp(target_satp);
    }
    switch_context(&current.context(), &next.context());
}

// Shared path for timer/external preemption and voluntary yield(). Idle stays
// outside the ready set and only runs when there is no ready work.
void reschedule() noexcept {
    require_switch_preconditions("sched::schedule()");
    HartScheduler& sched = HartScheduler::local();

    while(true) {
        const HartScheduler::switch_plan plan = sched.commit_reschedule();
        if(!plan) {
            return;
        }

        switch_to(*plan.from, *plan.to);
        finish_switch();

        // If `idle` resumed from an exiting thread whose finish_switch() woke a
        // waiter onto this hart's ready queue, dispatch it immediately instead
        // of returning to idle's wfi() until the next timer tick.
        if(!sched.is_idle(*plan.from)) {
            return;
        }
    }
}

}  // namespace

[[noreturn]] void start_hart(proc::Thread* idle_thread) noexcept {
    SEELE_ASSERT(idle_thread != nullptr, "sched::start_hart(nullptr)");
    require_switch_preconditions("sched::start_hart()");

    HartScheduler::local().bind_idle(*idle_thread);

    // The boot context is disposable and never resumed (idle() frees the boot
    // stack pages immediately on entry).
    proc::kernel_context boot_context{};
    switch_context(&boot_context, &idle_thread->context());
    SEELE_UNREACHABLE();
}

void finish_switch() noexcept {
    require_switch_preconditions("sched::finish_switch()");
    if(proc::Thread* const dead = HartScheduler::local().take_dying()) {
        proc::reap_thread(dead);
    }
}

proc::Thread* current() noexcept {
    return HartScheduler::local().current();
}

void might_sleep(std::source_location location) noexcept {
    const HartScheduler& sched = HartScheduler::local();
    const proc::Thread* const cur = sched.current();
    if(cur == nullptr) {
        debug::assert_fail(location,
                           "sched::current() != nullptr",
                           "might_sleep() without a current thread");
    }
    if(sched.is_idle(*cur)) {
        debug::assert_fail(location, "cur != idle", "might_sleep() from the idle thread");
    }
    if(Spinlock::held_depth() != 0) {
        debug::assert_fail(location,
                           "Spinlock::held_depth() == 0",
                           "might_sleep() while holding a spinlock");
    }
    if(!is_intr_on()) {
        debug::assert_fail(location,
                           "riscv::is_intr_on()",
                           "might_sleep() with interrupts disabled");
    }
}

void enqueue(proc::Thread* thread) noexcept {
    SEELE_ASSERT(thread != nullptr, "sched::enqueue(nullptr)");
    HartScheduler::local().enqueue(*thread);
}

SleepTicket prepare_sleep(SleepMode mode) noexcept {
    SEELE_ASSERT(!is_intr_on(), "sched::prepare_sleep() with interrupts enabled");
    return SleepTicket{HartScheduler::local().prepare_sleep(mode)};
}

void sleep(SleepTicket&& ticket) noexcept {
    const bool armed = ticket.consume();
    SEELE_ASSERT(armed, "sched::sleep() called with disarmed SleepTicket");
    require_switch_preconditions("sched::sleep()");

    const HartScheduler::switch_plan plan = HartScheduler::local().commit_sleep();
    if(!plan) {
        return;
    }
    switch_to(*plan.from, *plan.to);
    finish_switch();
}

void schedule() noexcept {
    reschedule();
}

void yield() noexcept {
    reschedule();
}

void wake(proc::Thread* thread) noexcept {
    if(thread == nullptr) {
        return;
    }

    const uint64_t target_cpu = thread->bound_hart(std::memory_order_acquire);
    if(target_cpu == UNBOUND_HART) {
        return;
    }

    HartScheduler::at(target_cpu).wake(*thread);
}

void interrupt(proc::Thread* thread, InterruptKind kind) noexcept {
    if(thread == nullptr) {
        return;
    }

    // Dekker store-load pair with prepare_sleep(): publish the interrupt bit
    // with seq_cst before inspecting bound_hart / sleep state.
    thread->set_interrupt_flag(interrupt_bit(kind), std::memory_order_seq_cst);

    const uint64_t target_cpu = thread->bound_hart(std::memory_order_acquire);
    if(target_cpu == UNBOUND_HART) {
        return;
    }

    HartScheduler::at(target_cpu).complete_interrupt(*thread, kind);
}

[[noreturn]] void exit_current() noexcept {
    require_switch_preconditions("sched::exit_current()");

    const HartScheduler::switch_plan plan = HartScheduler::local().commit_exit();
    switch_to(*plan.from, *plan.to);
    SEELE_UNREACHABLE();
}

}  // namespace sched
