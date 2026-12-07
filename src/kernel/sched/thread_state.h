#pragma once

// Hardware-independent scheduler thread lifecycle states and interruptibility
// predicates shared between `sched::RunQueue`, `proc::Thread`, and host tests.

#include <cstdint>

#include "sched/sleep_mode.h"

namespace sched {

// Sentinel for a thread that has not been bound to any hart's run queue yet.
inline constexpr uint64_t UNBOUND_HART = ~uint64_t{0};

// Explicit scheduler lifecycle of a thread.
//
// `Blocking*` states are two-phase sleep intermediate states set by
// `sched::prepare_sleep()` while local interrupts are disabled, before the
// thread exposes itself to a waker. A concurrent `sched::wake()` or matching
// `sched::interrupt()` that arrives before `sched::sleep()` acquires the
// target hart's lock flips `Blocking*` back to `Running`, so `sched::sleep()`
// returns immediately without losing the wake. Stored as uint32_t so RV64A word
// atomics operate natively without sub-word masking loops.
enum class ThreadState : uint32_t {
    Created,                // newly allocated; attached to process, not yet enqueued
    Ready,                  // runnable on its bound hart (in `ready`, or parked idle)
    Running,                // executing on its bound hart (`RunQueue::current() == this`)
    Blocking,               // preparing uninterruptible sleep with local interrupts disabled
    BlockingKillable,       // preparing killable sleep with local interrupts disabled
    BlockingInterruptible,  // preparing interruptible sleep with local interrupts disabled
    Blocked,                // parked in `sleeping` until woken by resource
    BlockedKillable,        // parked in `sleeping` until woken by resource or Kill
    BlockedInterruptible,   // parked in `sleeping` until woken by resource, Signal, or Kill
    Exiting,                // retired or cancelled; awaiting immediate destruction
};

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

inline constexpr uint32_t INTERRUPT_SIGNAL = 1u << 0;
inline constexpr uint32_t INTERRUPT_KILL = 1u << 1;

[[nodiscard]] constexpr uint32_t interrupt_bit(InterruptKind kind) noexcept {
    switch(kind) {
        case InterruptKind::Signal: return INTERRUPT_SIGNAL;
        case InterruptKind::Kill: return INTERRUPT_KILL;
    }
    return 0;
}

[[nodiscard]] constexpr uint32_t interrupt_mask(SleepMode mode) noexcept {
    switch(mode) {
        case SleepMode::Uninterruptible: return 0;
        case SleepMode::Killable: return INTERRUPT_KILL;
        case SleepMode::Interruptible: return INTERRUPT_SIGNAL | INTERRUPT_KILL;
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

[[nodiscard]] constexpr ThreadState to_blocking_state(SleepMode mode) noexcept {
    switch(mode) {
        case SleepMode::Uninterruptible: return ThreadState::Blocking;
        case SleepMode::Killable: return ThreadState::BlockingKillable;
        case SleepMode::Interruptible: return ThreadState::BlockingInterruptible;
    }
    return ThreadState::Blocking;
}

[[nodiscard]] constexpr ThreadState to_blocked_state(ThreadState state) noexcept {
    switch(state) {
        case ThreadState::Blocking: return ThreadState::Blocked;
        case ThreadState::BlockingKillable: return ThreadState::BlockedKillable;
        case ThreadState::BlockingInterruptible: return ThreadState::BlockedInterruptible;
        default: return ThreadState::Blocked;
    }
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

}  // namespace sched
