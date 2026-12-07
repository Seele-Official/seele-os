#include "sched/schedule.h"

#include <atomic>
#include <cstdint>

#include "hart.h"
#include "panic.h"
#include "riscv.h"
#include "concurrency/lock_guard.h"
#include "mm/vm.h"
#include "proc/process.h"
#include "sched/switch.h"

namespace sched {
using namespace riscv;

namespace {

// Validate common preconditions for context-switching entry points
// (reschedule, sleep, exit_current) and return the hart's current thread.
proc::Thread* require_switch_current(cpu* hart, const char* caller, bool allow_idle) noexcept {
    SEELE_ASSERT(!is_intr_on(), "{}: interruptible", caller);
    SEELE_ASSERT(hart->interrupt_depth == 0, "{}: spinlock", caller);
    proc::Thread* const current = hart->current;
    SEELE_ASSERT(current != nullptr, "{}: without a current thread", caller);
    SEELE_ASSERT(allow_idle || current != hart->idle, "{}: called from the idle thread", caller);
    SEELE_ASSERT(current->hart(std::memory_order_relaxed) == hart,
                 "{}: current thread does not belong to this hart",
                 caller);
    return current;
}

// Pop the next runnable thread under `hart->lock` (falling back to `idle` when
// `fallback_to_idle` is true), mark it Running, and install it as
// `hart->current`. Returns nullptr only when `fallback_to_idle` is false and
// `ready` is empty.
proc::Thread* pick_next_locked(cpu* hart,
                               proc::Thread* current,
                               bool fallback_to_idle,
                               const char* caller) noexcept {
    proc::Thread* next = hart->ready.pop_front();
    if(next == nullptr) {
        if(!fallback_to_idle) {
            return nullptr;
        }
        next = hart->idle;
    }
    SEELE_ASSERT(next != current, "{}: current thread was already ready", caller);
    SEELE_ASSERT(next->state(std::memory_order_acquire) == proc::ThreadState::Ready,
                 "{}: next thread is not ready (state={})",
                 caller,
                 proc::thread_state_name(next->state(std::memory_order_relaxed)));

    next->set_state(proc::ThreadState::Running, std::memory_order_release);
    hart->current = next;
    return next;
}

// Switch `satp` whenever `current` and `next` belong to different processes,
// swap kernel contexts, and (when `ReapDying` is true) immediately reclaim any
// exited thread left in `mycpu()->dying_thread` now that we are on the resumed
// thread's stack and address space. Switching `satp` before `switch_context()`
// is safe because all shared kernel mappings (direct map, heap, and root-508
// kernel-stack window) are identical across every process root page table.
template <bool ReapDying = true>
void switch_to(proc::Thread* current, proc::Thread* next) noexcept {
    if(&current->process() != &next->process()) {
        const uint64_t target_satp = next->process().satp();
        SEELE_ASSERT(target_satp != 0, "sched: switching to a process with zero satp");
        vm::switch_satp(target_satp);
    }
    switch_context(&current->context(), &next->context());
    if constexpr(ReapDying) {
        proc::reap_dying();
    }
}

// Shared path for timer/external preemption and voluntary yield(). Idle stays
// outside the ready queue and only runs when there is no ready work.
void reschedule() noexcept {
    cpu* const hart = mycpu();
    proc::Thread* const current = require_switch_current(hart, "sched::schedule()", true);

    while(true) {
        proc::Thread* next = nullptr;
        {
            LockGuard guard{hart->lock};

            SEELE_ASSERT(current->state(std::memory_order_acquire) == proc::ThreadState::Running,
                         "sched::schedule(): current thread is not running (state={})",
                         proc::thread_state_name(current->state(std::memory_order_relaxed)));

            next = pick_next_locked(hart, current, false, "sched::schedule()");
            // With no other ready thread, keep the current one running rather than
            // giving its hart to idle.
            if(next == nullptr) {
                return;
            }

            current->set_state(proc::ThreadState::Ready, std::memory_order_release);
            if(current != hart->idle) {
                hart->ready.push_back(current);
            }
        }

        switch_to(current, next);

        // If `idle` resumed from an exiting thread whose reap_dying() woke a
        // waiter onto this hart's ready queue, dispatch it immediately instead
        // of returning to idle's wfi() until the next timer tick.
        if(current != hart->idle) {
            return;
        }
    }
}

}  // namespace

void enqueue(proc::Thread* thread) noexcept {
    SEELE_ASSERT(thread != nullptr, "sched::enqueue(nullptr)");

    cpu* const hart = mycpu();
    LockGuard guard{hart->lock};

    SEELE_ASSERT(thread != hart->idle, "sched::enqueue(): idle thread never enters ready");
    SEELE_ASSERT(thread->state(std::memory_order_acquire) == proc::ThreadState::Created,
                 "sched::enqueue(): thread is not newly created (state={})",
                 proc::thread_state_name(thread->state(std::memory_order_relaxed)));
    SEELE_ASSERT(thread->hart(std::memory_order_acquire) == nullptr,
                 "sched::enqueue(): thread is already bound to a hart");

    thread->bind_hart(hart, std::memory_order_release);
    thread->set_state(proc::ThreadState::Ready, std::memory_order_release);
    hart->ready.push_back(thread);
}

void prepare_sleep() noexcept {
    const bool ready = prepare_sleep(SleepMode::Uninterruptible);
    SEELE_ASSERT(ready, "sched::prepare_sleep(Uninterruptible) returned false");
}

bool prepare_sleep(SleepMode mode) noexcept {
    cpu* const hart = mycpu();
    SEELE_ASSERT(!is_intr_on(), "sched::prepare_sleep() with interrupts enabled");
    proc::Thread* const current = hart->current;
    SEELE_ASSERT(current != nullptr, "sched::prepare_sleep() without a current thread");
    SEELE_ASSERT(current != hart->idle, "sched::prepare_sleep() from the idle thread");
    SEELE_ASSERT(current->hart(std::memory_order_relaxed) == hart,
                 "sched::prepare_sleep(): current thread does not belong to this hart");
    SEELE_ASSERT(current->state(std::memory_order_relaxed) == proc::ThreadState::Running,
                 "sched::prepare_sleep(): current thread is not running (state={})",
                 proc::thread_state_name(current->state(std::memory_order_relaxed)));

    if(mode == SleepMode::Uninterruptible) {
        current->set_state(proc::ThreadState::Blocking, std::memory_order_release);
        return true;
    }

    if(current->has_pending_interrupt(mode, std::memory_order_acquire)) {
        return false;
    }

    // Dekker store-load pair with sched::interrupt(): publish Blocking* with
    // seq_cst before re-checking pending interrupt flags with seq_cst so
    // neither side can miss the other.
    current->set_state(proc::to_blocking_state(mode), std::memory_order_seq_cst);
    if(current->has_pending_interrupt(mode, std::memory_order_seq_cst)) {
        // Serialize rollback under hart->lock with any concurrent
        // sched::interrupt() that may have observed Blocking* above, preventing
        // a delayed Running store from racing with a subsequent prepare_sleep().
        LockGuard guard{hart->lock};
        current->set_state(proc::ThreadState::Running, std::memory_order_release);
        return false;
    }

    return true;
}

void sleep() noexcept {
    cpu* const hart = mycpu();
    proc::Thread* const current = require_switch_current(hart, "sched::sleep()", false);

    proc::Thread* next = nullptr;
    {
        LockGuard guard{hart->lock};

        const auto state = current->state(std::memory_order_acquire);
        if(state == proc::ThreadState::Running) {
            // A concurrent wake() or interrupt() arrived after prepare_sleep()
            // and flipped Blocking* back to Running; consume it without
            // parking.
            return;
        }
        SEELE_ASSERT(proc::is_blocking(state),
                     "sched::sleep() requires prepare_sleep() (state={})",
                     proc::thread_state_name(state));

        next = pick_next_locked(hart, current, true, "sched::sleep()");
        current->set_state(proc::to_blocked_state(state), std::memory_order_release);
        hart->sleeping.push_back(current);
    }

    switch_to(current, next);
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

    cpu* const target_cpu = thread->hart(std::memory_order_acquire);
    if(target_cpu == nullptr) {
        return;
    }

    LockGuard guard{target_cpu->lock};

    const auto state = thread->state(std::memory_order_acquire);
    if(proc::is_blocking(state)) {
        // Early wake: the thread has not entered cpu->sleeping yet. Flipping
        // Blocking* -> Running tells sleep() to return immediately.
        thread->set_state(proc::ThreadState::Running, std::memory_order_release);
        return;
    }

    if(proc::is_blocked(state)) {
        // Under target_cpu->lock, Blocked* holds iff the thread is linked in
        // target_cpu->sleeping, so unlinking is O(1).
        target_cpu->sleeping.erase(thread);
        thread->set_state(proc::ThreadState::Ready, std::memory_order_release);
        target_cpu->ready.push_back(thread);
    }
}

void interrupt(proc::Thread* thread, InterruptKind kind) noexcept {
    if(thread == nullptr) {
        return;
    }

    // Dekker store-load pair with prepare_sleep(): publish the interrupt bit
    // with seq_cst before inspecting the thread's sleep state with seq_cst.
    thread->set_interrupt_flag(proc::interrupt_bit(kind), std::memory_order_seq_cst);

    cpu* const target_cpu = thread->hart(std::memory_order_acquire);
    if(target_cpu == nullptr) {
        return;
    }

    LockGuard guard{target_cpu->lock};

    const auto state = thread->state(std::memory_order_seq_cst);
    if(!proc::matches_interrupt(state, kind)) {
        return;
    }

    if(proc::is_blocking(state)) {
        thread->set_state(proc::ThreadState::Running, std::memory_order_release);
        return;
    }

    if(proc::is_blocked(state)) {
        target_cpu->sleeping.erase(thread);
        thread->set_state(proc::ThreadState::Ready, std::memory_order_release);
        target_cpu->ready.push_back(thread);
    }
}

[[noreturn]] void exit_current() noexcept {
    cpu* const hart = mycpu();
    proc::Thread* const current = require_switch_current(hart, "sched::exit_current()", false);

    proc::Thread* next = nullptr;
    {
        LockGuard guard{hart->lock};

        SEELE_ASSERT(current->state(std::memory_order_acquire) == proc::ThreadState::Running,
                     "sched::exit_current(): current thread is not running (state={})",
                     proc::thread_state_name(current->state(std::memory_order_relaxed)));
        SEELE_ASSERT(hart->dying_thread == nullptr,
                     "sched::exit_current(): previous dying thread was not reaped");

        current->set_state(proc::ThreadState::Exiting, std::memory_order_release);
        next = pick_next_locked(hart, current, true, "sched::exit_current()");
        hart->dying_thread = current;
    }

    switch_to<false>(current, next);
    SEELE_UNREACHABLE();
}

}  // namespace sched
