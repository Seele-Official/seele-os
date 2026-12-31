#pragma once

#include <source_location>

#include "diag/panic.h"
#include "sched/sleep_mode.h"

namespace proc {
class Thread;
}

// Per-hart scheduling of threads with cross-hart wake and interrupt support.
//
// `sleep()`, `schedule()`, `yield()`, and `exit_current()` require a current
// thread, local interrupts disabled, and no spinlock held: lock ownership and
// interrupt nesting belong to the hart, not to the thread.
//
// Each hart's scheduler lock (one per hart in `sched/schedule.cc`) is a strict
// kernel-wide leaf lock: while holding it, code must never acquire any other
// lock or call normal `LOG_*` paths. This allows blocking primitives
// (`Primitive::m_lock -> scheduler lock`) and `Process` (`Process::m_lock ->
// scheduler lock`) to call `wake()` / `interrupt()` while holding their own
// spinlocks.
//
// Blocking uses a two-phase handshake linked by a linear `SleepTicket`:
// 1. Disable local interrupts and take the resource lock.
// 2. Call `prepare_sleep(mode)` to check pending interrupts (for Killable /
//    Interruptible) and mark the current thread `Blocking*`, returning an armed
//    `SleepTicket`; publish the thread/waiter to the wait structure.
// 3. Release the resource lock (leaving local interrupts disabled) and pass
//    `std::move(ticket)` to `sleep()`.
// If `wake()` or a matching `interrupt()` arrives between step 2 and step 3, it
// flips `Blocking*` back to `Running` under the target hart's lock, and
// `sleep()` consumes the ticket and returns without parking.
namespace sched {

// Move-only linear capability token linking `prepare_sleep()` to `sleep()`.
// An armed ticket must be consumed by `sched::sleep()` before destruction.
class [[nodiscard]] SleepTicket {
public:
    constexpr SleepTicket() noexcept = default;

    ~SleepTicket() noexcept {
        SEELE_ASSERT(!m_armed, "sched::SleepTicket destroyed without calling sched::sleep()");
    }

    SleepTicket(const SleepTicket&) = delete;
    SleepTicket& operator= (const SleepTicket&) = delete;

    constexpr SleepTicket(SleepTicket&& other) noexcept : m_armed(other.m_armed) {
        other.m_armed = false;
    }

    SleepTicket& operator= (SleepTicket&& other) noexcept {
        if(this != &other) {
            SEELE_ASSERT(!m_armed, "sched::SleepTicket overwritten without calling sched::sleep()");
            m_armed = other.m_armed;
            other.m_armed = false;
        }
        return *this;
    }

    [[nodiscard]] explicit constexpr operator bool() const noexcept {
        return m_armed;
    }

private:
    friend SleepTicket prepare_sleep(SleepMode mode) noexcept;
    friend void sleep(SleepTicket&& ticket) noexcept;

    explicit constexpr SleepTicket(bool armed) noexcept : m_armed(armed) {}

    [[nodiscard]] bool consume() noexcept {
        const bool was_armed = m_armed;
        m_armed = false;
        return was_armed;
    }

    bool m_armed = false;
};

// Perform the one-way boot-to-idle handoff on the calling hart: create and
// attach this hart's idle thread (running `idle_entry`) in `PID 0`, bind it as
// this hart's fallback/current thread under `Process::m_lock -> scheduler
// lock`, and switch onto its kernel context. Requires `proc::init()` to have
// run, local interrupts disabled, and no spinlock held. Never returns.
[[noreturn]] void start_hart(void (*idle_entry)()) noexcept;

// Complete post-switch cleanup on the resumed thread's stack and address space
// (reclaiming any exited thread just retired by `exit_current()`). Requires
// local interrupts disabled and no spinlock held. Called automatically after
// `switch_context()` in `schedule()`/`sleep()` and at thread trampoline entry.
void finish_switch() noexcept;

// Return the thread currently executing on this hart, or nullptr before
// `start_hart()`. Lockless and assert-free so panic/stacktrace paths are safe.
[[nodiscard]] proc::Thread* current() noexcept;

// Sleep-context contract sentinel: assert that the caller runs in a non-idle
// thread, holds no spinlock, and has local interrupts enabled. Attributes any
// failure to the caller's `location`.
void might_sleep(std::source_location location = std::source_location::current()) noexcept;

// Bind a newly created thread (`ThreadState::Created`, unbound) to the current
// hart and append it to its ready queue in `ThreadState::Ready`. Called by
// `proc::Process` while holding `Process::m_lock` so no observer ever sees an
// unbound or `Created` thread.
void enqueue(proc::Thread* thread) noexcept;

// Two-phase sleep preparation with interruptibility `mode` (defaults to
// `Uninterruptible`), returning a linear `SleepTicket` before publishing to a
// waker.
//
// Requires local interrupts disabled (kept disabled until `sleep()` returns)
// and `current->state == Running`. May be called while holding a synchronization
// primitive's spinlock; does not acquire the scheduler lock.
//
// For `Killable` / `Interruptible` modes, checks pending interrupts via a
// Dekker store-load pair (`Blocking*` store vs `m_interrupt_flags` load). If a
// matching interrupt is already pending, restores `Running` (under the scheduler
// lock if `Blocking*` was already published) and returns a disarmed ticket
// without publishing the waiter. Otherwise leaves state `Blocking*` and returns
// an armed `SleepTicket`.
[[nodiscard]] SleepTicket prepare_sleep(SleepMode mode = SleepMode::Uninterruptible) noexcept;

// Complete a two-phase sleep initiated by `prepare_sleep()`, consuming `ticket`.
//
// If a concurrent `wake()` or `interrupt()` already flipped `Blocking* ->
// Running`, returns immediately without switching. Otherwise transitions
// `Blocking* -> Blocked*`, appends the thread to this hart's sleeping queue,
// and switches to the next ready thread (or idle if none is ready).
//
// Requires local interrupts disabled and no spinlock held.
void sleep(SleepTicket&& ticket) noexcept;

// Give the hart to the next ready thread and put the current one back at the
// tail of the run queue. Called from the trap path for every timer tick and for
// every serviced external interrupt; returns immediately when nothing is ready.
// The idle thread is not one of the candidates: a hart runs idle only when the
// ready list is empty, so a running thread is never preempted in favour of it.
void schedule() noexcept;

// Hand the hart to another ready thread, keeping this one runnable.
void yield() noexcept;

// Wake a thread that is `Blocking*` or `Blocked*`. Safe from any hart and from
// interrupt handlers (and while holding an external wait-queue spinlock):
// acquires the target thread's run-queue lock as a strict leaf lock.
//
// - `Blocking* -> Running` (early wake consumed by `sleep()` without parking).
// - `Blocked*  -> Ready`   (removed from target hart's sleeping queue in O(1)
//                           and appended to its ready queue).
// - Other states / nullptr are a no-op; non-null threads must already be bound
//   to a hart.
//
// Does not switch contexts directly; when moving a `Blocked*` thread onto a
// remote idle hart's ready queue, sends a wakeup IPI via `hart::send_ipi()`
// after releasing the scheduler lock.
void wake(proc::Thread* thread) noexcept;

// Record an interrupt (`Signal` or `Kill`) on `thread` and wake it if its
// current sleep state is interruptible by `kind`. Safe from any hart (and
// while holding `Process::m_lock`): acquires the target run-queue lock as a
// leaf lock. Non-null threads must already be bound to a hart.
void interrupt(proc::Thread* thread, InterruptKind kind) noexcept;

// Retire the current non-idle thread and switch to the next ready thread (or
// idle). The retired thread is parked in this hart's run queue and immediately
// reclaimed by `finish_switch()` once execution lands on the target thread's
// stack.
//
// Requires local interrupts disabled and no spinlock held. Never returns.
[[noreturn]] void exit_current() noexcept;

}  // namespace sched
