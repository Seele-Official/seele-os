#pragma once

// Scheduling unit (`Thread`) and RAII kernel stack (`KernelStack`).
//
// Each `Thread` holds a strong `ProcessHandle` (`RefPtr<Process>`) to its
// owning `Process` and owns its guarded kernel stack slot via `KernelStack`.
// User threads are created and enqueued atomically through
// `Process::spawn_user_thread()`, so every user thread runs to completion and
// releases its `ProcessHandle` in `Process::reap_thread()` with no reference
// cycles. `PID 0` (the kernel system process) lives for the lifetime of the
// kernel, so its `idle` and worker kernel threads may also hold `ProcessHandle`.

#include <atomic>
#include <cstdint>

#include "mm/addr.h"
#include "proc/context.h"
#include "sched/sleep_mode.h"
#include "util/list.h"
#include "util/ref_ptr.h"

struct cpu;

namespace proc {

class Process;

using ProcessHandle = RefPtr<Process>;

// Globally unique monotonic thread identifier (1, 2, ...); 0 is reserved.
using Tid = uint64_t;
constexpr Tid INVALID_TID = 0;

// RAII owner of one guarded kernel stack slot allocated from the shared
// root-508 window (`vm::k::alloc_stack()`). The guard page is excluded
// from `[base(), top())`.
class KernelStack {
public:
    constexpr KernelStack() noexcept = default;

    ~KernelStack() noexcept {
        reset();
    }

    KernelStack(const KernelStack&) = delete;
    KernelStack& operator= (const KernelStack&) = delete;

    KernelStack(KernelStack&& other) noexcept : m_base(other.m_base), m_size(other.m_size) {
        other.m_base = Vaddr{};
        other.m_size = 0;
    }

    KernelStack& operator= (KernelStack&& other) noexcept {
        if(this != &other) {
            reset();
            m_base = other.m_base;
            m_size = other.m_size;
            other.m_base = Vaddr{};
            other.m_size = 0;
        }
        return *this;
    }

    // Allocate a guarded `vm::k::STACK_SIZE` stack slot. Panics if slots or
    // physical pages are exhausted.
    [[nodiscard]] static KernelStack allocate() noexcept;

    // Idempotently return the stack slot to `vm::k::free_stack()`.
    void reset() noexcept;

    [[nodiscard]] explicit operator bool() const noexcept {
        return m_size != 0;
    }

    [[nodiscard]] Vaddr base() const noexcept {
        return m_base;
    }

    [[nodiscard]] uint64_t size() const noexcept {
        return m_size;
    }

    [[nodiscard]] Vaddr top() const noexcept {
        return m_base + m_size;
    }

private:
    KernelStack(Vaddr base, uint64_t size) noexcept : m_base(base), m_size(size) {}

    Vaddr m_base{};
    uint64_t m_size = 0;
};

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
    Running,                // executing on its bound hart (`cpu->current == this`)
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

[[nodiscard]] constexpr uint32_t interrupt_bit(sched::InterruptKind kind) noexcept {
    switch(kind) {
        case sched::InterruptKind::Signal: return INTERRUPT_SIGNAL;
        case sched::InterruptKind::Kill: return INTERRUPT_KILL;
    }
    return 0;
}

[[nodiscard]] constexpr uint32_t interrupt_mask(sched::SleepMode mode) noexcept {
    switch(mode) {
        case sched::SleepMode::Uninterruptible: return 0;
        case sched::SleepMode::Killable: return INTERRUPT_KILL;
        case sched::SleepMode::Interruptible: return INTERRUPT_SIGNAL | INTERRUPT_KILL;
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

[[nodiscard]] constexpr ThreadState to_blocking_state(sched::SleepMode mode) noexcept {
    switch(mode) {
        case sched::SleepMode::Uninterruptible: return ThreadState::Blocking;
        case sched::SleepMode::Killable: return ThreadState::BlockingKillable;
        case sched::SleepMode::Interruptible: return ThreadState::BlockingInterruptible;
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

[[nodiscard]] constexpr bool matches_interrupt(ThreadState state,
                                               sched::InterruptKind kind) noexcept {
    switch(kind) {
        case sched::InterruptKind::Signal:
            return state == ThreadState::BlockingInterruptible ||
                   state == ThreadState::BlockedInterruptible;
        case sched::InterruptKind::Kill:
            return state == ThreadState::BlockingKillable ||
                   state == ThreadState::BlockedKillable ||
                   state == ThreadState::BlockingInterruptible ||
                   state == ThreadState::BlockedInterruptible;
    }
    return false;
}

// One schedulable execution context within a `Process`.
//
// Kernel threads belong to `PID 0` (`kernel_proc()`) and store their entry
// function in `m_entry`; user threads leave `m_entry == nullptr` and enter
// U-mode via the initial `trap::trap_frame` at the top of `m_kstack`.
//
// A thread can reside simultaneously in a scheduler queue (`SchedList`, owned
// by its bound `cpu`) and in its owning process's thread list (`ProcList`).
class Thread {
public:
    ~Thread() noexcept;

    Thread(const Thread&) = delete;
    Thread& operator= (const Thread&) = delete;
    Thread(Thread&&) = delete;
    Thread& operator= (Thread&&) = delete;

    [[nodiscard]] Tid tid() const noexcept {
        return m_tid;
    }

    // Owning process. Kept alive by `m_process` for the lifetime of this `Thread`.
    [[nodiscard]] Process& process() const noexcept {
        return *m_process;
    }

    [[nodiscard]] const KernelStack& kstack() const noexcept {
        return m_kstack;
    }

    [[nodiscard]] kernel_context& context() noexcept {
        return m_context;
    }

    [[nodiscard]] const kernel_context& context() const noexcept {
        return m_context;
    }

    [[nodiscard]] ThreadState
        state(std::memory_order order = std::memory_order_acquire) const noexcept {
        return m_state.load(order);
    }

    [[nodiscard]] ::cpu* hart(std::memory_order order = std::memory_order_acquire) const noexcept {
        return m_hart.load(order);
    }

    [[nodiscard]] bool is_user() const noexcept {
        return m_entry == nullptr;
    }

    [[nodiscard]] void (*entry() const noexcept)() {
        return m_entry;
    }

    // Scheduler state transitions (used by `sched::` and `kmain` idle handoff).
    void set_state(ThreadState next, std::memory_order order = std::memory_order_release) noexcept {
        m_state.store(next, order);
    }

    void bind_hart(::cpu* hart, std::memory_order order = std::memory_order_release) noexcept {
        m_hart.store(hart, order);
    }

    [[nodiscard]] uint32_t
        interrupt_flags(std::memory_order order = std::memory_order_acquire) const noexcept {
        return m_interrupt_flags.load(order);
    }

    [[nodiscard]] bool
        has_pending_interrupt(sched::SleepMode mode,
                              std::memory_order order = std::memory_order_acquire) const noexcept {
        const uint32_t mask = interrupt_mask(mode);
        return mask != 0 && (m_interrupt_flags.load(order) & mask) != 0;
    }

    void set_interrupt_flag(uint32_t bits,
                            std::memory_order order = std::memory_order_seq_cst) noexcept {
        m_interrupt_flags.fetch_or(bits, order);
    }

    void clear_interrupt_flags(uint32_t bits,
                               std::memory_order order = std::memory_order_release) noexcept {
        m_interrupt_flags.fetch_and(~bits, order);
    }

private:
    friend class Process;

    // Private constructors: only `Process` creates threads so every thread is
    // registered in `Process::m_threads`.
    Thread(ProcessHandle owner, void (*entry)()) noexcept;
    Thread(ProcessHandle owner, Vaddr entry_pc, Vaddr user_sp, uint64_t arg = 0) noexcept;

    // Reclaim the kernel stack early (called by `Process::reap_thread()` before
    // opening the process exit latch). Idempotent with `~Thread()`.
    void reclaim_stack() noexcept {
        m_kstack.reset();
    }

    Tid m_tid;
    ProcessHandle m_process;
    kernel_context m_context{};
    KernelStack m_kstack;
    void (*m_entry)() = nullptr;
    std::atomic<ThreadState> m_state{ThreadState::Created};
    std::atomic<uint32_t> m_interrupt_flags{0};
    std::atomic<::cpu*> m_hart{nullptr};
    IntrusiveLink<Thread> m_sched_link{};
    IntrusiveLink<Thread> m_proc_link{};

public:
    using SchedList = MemberIntrusiveList<Thread, &Thread::m_sched_link>;
    using ProcList = MemberIntrusiveList<Thread, &Thread::m_proc_link>;
};

static_assert(std::atomic<ThreadState>::is_always_lock_free,
              "ThreadState atomics must not require libatomic helpers");
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "Interrupt flag atomics must not require libatomic helpers");
static_assert(std::atomic<::cpu*>::is_always_lock_free,
              "hart pointer atomics must not require libatomic helpers");

}  // namespace proc
