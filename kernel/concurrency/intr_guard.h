#pragma once

#include "arch/riscv.h"
#include "concurrency/spinlock.h"
#include "diag/panic.h"

// RAII guard that disables S-mode interrupts (sstatus.SIE) for the lifetime of
// the enclosing scope and restores their previous state on exit.
//
// Intended for short interrupt-masked sections that do not own a Spinlock, in
// particular the two-phase sleep handshake (prepare_sleep() + sleep()) and
// voluntary yield(). Unlike Spinlock, IntrGuard stores the saved SIE state on
// the thread's stack and does not touch Spinlock's per-hart nesting depth, so a
// thread may safely sleep or yield while an IntrGuard is active and may freely
// nest IntrGuard with Spinlock/LockGuard in LIFO order.
//
// Deliberately non-copyable and non-movable so interrupt masking cannot outlive
// the scope that established it.
//
// Only usable once the kernel runs in S-mode: the interrupt flag is sstatus.SIE.
class IntrGuard {
public:
    [[nodiscard]] IntrGuard() noexcept : m_was_enabled(riscv::intr_save()) {}

    ~IntrGuard() noexcept {
        if(m_was_enabled) {
            SEELE_ASSERT(Spinlock::held_depth() == 0,
                         "IntrGuard: restoring interrupts while holding a spinlock");
        }
        riscv::intr_restore(m_was_enabled);
    }

    IntrGuard(const IntrGuard&) = delete;
    IntrGuard& operator= (const IntrGuard&) = delete;
    IntrGuard(IntrGuard&&) = delete;
    IntrGuard& operator= (IntrGuard&&) = delete;

private:
    bool m_was_enabled;
};
