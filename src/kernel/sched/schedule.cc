#include "sched/schedule.h"

#include <atomic>
#include <cstdint>
#include <type_traits>

#include "hart.h"
#include "panic.h"
#include "riscv.h"
#include "concurrency/spinlock.h"
#include "mm/vm.h"
#include "proc/context.h"
#include "proc/process.h"
#include "sched/run_queue.h"
#include "sched/switch.h"
#include "sched/thread_state.h"

namespace sched {
using namespace riscv;

namespace {

using HartRunQueue = RunQueue<proc::Thread, Spinlock>;

static_assert(std::is_trivially_destructible_v<HartRunQueue>,
              "HartRunQueue must be trivially destructible for static PerHart storage");
static_assert(UNBOUND_HART >= MAX_HARTS,
              "UNBOUND_HART must not collide with any valid dense cpuid");

constinit PerHart<HartRunQueue> g_runqueues{};

void require_switch_preconditions(const char* caller) noexcept {
    SEELE_ASSERT(!is_intr_on(), "{}: interruptible", caller);
    SEELE_ASSERT(Spinlock::held_depth() == 0, "{}: spinlock", caller);
}

// Switch `satp` whenever `current` and `next` belong to different processes,
// swap kernel contexts, and (when `FinishSwitch` is true) immediately reclaim
// any exited thread parked by `exit_current()` now that we are on the resumed
// thread's stack and address space. Switching `satp` before `switch_context()`
// is safe because all shared kernel mappings (direct map, heap, and root-508
// kernel-stack window) are identical across every process root page table.
template <bool FinishSwitch = true>
void switch_to(proc::Thread& current, proc::Thread& next) noexcept {
    if(&current.process() != &next.process()) {
        const uint64_t target_satp = next.process().satp();
        SEELE_ASSERT(target_satp != 0, "sched: switching to a process with zero satp");
        vm::switch_satp(target_satp);
    }
    switch_context(&current.context(), &next.context());
    if constexpr(FinishSwitch) {
        finish_switch();
    }
}

// Shared path for timer/external preemption and voluntary yield(). Idle stays
// outside the ready queue and only runs when there is no ready work.
void reschedule() noexcept {
    require_switch_preconditions("sched::schedule()");
    const uint64_t self = cpuid();
    HartRunQueue& rq = g_runqueues.local();

    while(true) {
        const HartRunQueue::switch_plan plan = rq.commit_reschedule(self);
        if(!plan) {
            return;
        }

        switch_to(*plan.from, *plan.to);

        // If `idle` resumed from an exiting thread whose finish_switch() woke a
        // waiter onto this hart's ready queue, dispatch it immediately instead
        // of returning to idle's wfi() until the next timer tick.
        if(!rq.is_idle(*plan.from)) {
            return;
        }
    }
}

}  // namespace

[[noreturn]] void start_hart(proc::Thread* idle_thread) noexcept {
    SEELE_ASSERT(idle_thread != nullptr, "sched::start_hart(nullptr)");
    require_switch_preconditions("sched::start_hart()");

    g_runqueues.local().bind_idle(*idle_thread, cpuid());

    // The boot context is disposable and never resumed (idle() frees the boot
    // stack pages immediately on entry).
    proc::kernel_context boot_context{};
    switch_context(&boot_context, &idle_thread->context());
    SEELE_UNREACHABLE();
}

void finish_switch() noexcept {
    require_switch_preconditions("sched::finish_switch()");
    if(proc::Thread* const dead = g_runqueues.local().take_dying()) {
        proc::reap_thread(dead);
    }
}

proc::Thread* current() noexcept {
    return g_runqueues.local().current();
}

bool is_idle() noexcept {
    const HartRunQueue& rq = g_runqueues.local();
    const proc::Thread* const cur = rq.current();
    return cur != nullptr && rq.is_idle(*cur);
}

void might_sleep(std::source_location location) noexcept {
    const HartRunQueue& rq = g_runqueues.local();
    const proc::Thread* const cur = rq.current();
    if(cur == nullptr) {
        debug::assert_fail(location,
                           "sched::current() != nullptr",
                           "might_sleep() without a current thread");
    }
    if(rq.is_idle(*cur)) {
        debug::assert_fail(location, "!sched::is_idle()", "might_sleep() from the idle thread");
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
    const uint64_t self = cpuid();
    g_runqueues.at(self).enqueue(*thread, self);
}

SleepTicket prepare_sleep() noexcept {
    SleepTicket ticket = prepare_sleep(SleepMode::Uninterruptible);
    SEELE_ASSERT(static_cast<bool>(ticket),
                 "sched::prepare_sleep(Uninterruptible) returned disarmed");
    return ticket;
}

SleepTicket prepare_sleep(SleepMode mode) noexcept {
    SEELE_ASSERT(!is_intr_on(), "sched::prepare_sleep() with interrupts enabled");
    return SleepTicket{g_runqueues.local().prepare_sleep(mode, cpuid())};
}

void sleep(SleepTicket&& ticket) noexcept {
    const bool armed = ticket.consume();
    SEELE_ASSERT(armed, "sched::sleep() called with disarmed SleepTicket");
    require_switch_preconditions("sched::sleep()");

    const HartRunQueue::switch_plan plan = g_runqueues.local().commit_sleep(cpuid());
    if(!plan) {
        return;
    }
    switch_to(*plan.from, *plan.to);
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

    g_runqueues.at(target_cpu).wake(*thread);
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

    g_runqueues.at(target_cpu).complete_interrupt(*thread, kind);
}

[[noreturn]] void exit_current() noexcept {
    require_switch_preconditions("sched::exit_current()");

    const HartRunQueue::switch_plan plan = g_runqueues.local().commit_exit(cpuid());
    switch_to<false>(*plan.from, *plan.to);
    SEELE_UNREACHABLE();
}

}  // namespace sched
