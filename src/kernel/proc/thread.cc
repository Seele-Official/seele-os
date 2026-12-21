#include "proc/thread.h"

#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>

#include "arch/riscv.h"
#include "arch/trap.h"
#include "diag/panic.h"
#include "mm/heap.h"
#include "mm/vm.h"
#include "proc/process.h"
#include "sched/schedule.h"

static_assert(sizeof(proc::Thread) <= heap::MAX_SIZE,
              "proc::Thread must fit in one kernel heap size class");

namespace proc {
namespace {

std::atomic<Tid> g_next_tid{1};

[[nodiscard]] Tid allocate_tid() noexcept {
    return g_next_tid.fetch_add(1, std::memory_order_relaxed);
}

// First-time entry for a kernel thread. Reached via `sched::switch_context()`
// with local interrupts disabled (`SIE == 0`). Reaps any thread that just
// exited on this hart before entering `entry`, and retires the thread
// automatically if `entry` returns.
[[noreturn]] void kernel_thread_trampoline() noexcept {
    SEELE_ASSERT(!riscv::is_intr_on(), "proc: kernel trampoline entered with interrupts enabled");
    sched::finish_switch();

    Thread* const current = sched::current();
    SEELE_ASSERT(current != nullptr && current->entry() != nullptr,
                 "proc: kernel trampoline without entry");
    void (*const entry)() = current->entry();
    entry();

    riscv::intr_off();
    sched::exit_current();
}

// First-time kernel entry for a user-mode thread. Reached via
// `sched::switch_context()` with local interrupts disabled (`SIE == 0`) and
// `satp` already switched to the user process page table. Reaps any thread
// that just exited on this hart, honors any pending process termination before
// entering U-mode, then hands the pre-populated `trap_frame` at the top of
// this thread's kernel stack directly to `trap::enter_user()`.
[[noreturn]] void user_thread_trampoline() noexcept {
    SEELE_ASSERT(!riscv::is_intr_on(), "proc: user trampoline entered with interrupts enabled");
    sched::finish_switch();

    Thread* const current = sched::current();
    SEELE_ASSERT(current != nullptr, "proc: user trampoline without current thread");

    if(current->process().is_exiting()) {
        sched::exit_current();
    }

    const Vaddr kstack_top = current->kstack().top();
    auto* const frame = to_pointer<trap::trap_frame>(kstack_top - sizeof(trap::trap_frame));
    trap::enter_user(frame, trap::local_scratch());
}

}  // namespace

KernelStack KernelStack::allocate() noexcept {
    const std::optional<Vaddr> base = vm::k::alloc_stack();
    if(!base.has_value()) {
        SEELE_PANIC("proc: out of kernel stack slots");
    }
    return KernelStack{*base, vm::k::STACK_SIZE};
}

void KernelStack::reset() noexcept {
    if(m_size != 0) {
        const Vaddr base = m_base;
        m_base = Vaddr{};
        m_size = 0;
        vm::k::free_stack(base);
    }
}

Thread::Thread(ProcessHandle owner, void (*entry)()) noexcept :
    m_tid(allocate_tid()), m_process(std::move(owner)), m_kstack(KernelStack::allocate()),
    m_entry(entry) {
    SEELE_ASSERT(m_tid != INVALID_TID, "proc: invalid kernel tid");
    SEELE_ASSERT(static_cast<bool>(m_process), "proc: kernel thread without owner process");
    SEELE_ASSERT(m_kstack, "proc: kernel thread without stack");
    SEELE_ASSERT(m_entry != nullptr, "proc: kernel thread with null entry");

    m_context.ra = reinterpret_cast<uintptr_t>(&kernel_thread_trampoline);
    m_context.sp = to_uint64(m_kstack.top());
}

Thread::Thread(ProcessHandle owner, Vaddr entry_pc, Vaddr user_sp, uint64_t arg) noexcept :
    m_tid(allocate_tid()), m_process(std::move(owner)), m_kstack(KernelStack::allocate()),
    m_entry(nullptr) {
    SEELE_ASSERT(m_tid != INVALID_TID, "proc: invalid user tid");
    SEELE_ASSERT(static_cast<bool>(m_process), "proc: user thread without owner process");
    SEELE_ASSERT(m_kstack, "proc: user thread without stack");
    SEELE_ASSERT(to_uint64(user_sp) % 16 == 0,
                 "proc: user stack pointer {:#018x} is not 16-byte aligned",
                 to_uint64(user_sp));

    const Vaddr frame_va = m_kstack.top() - sizeof(trap::trap_frame);
    auto* const frame = to_pointer<trap::trap_frame>(frame_va);
    *frame = trap::trap_frame{};
    frame->a0 = arg;
    frame->sepc = to_uint64(entry_pc);
    frame->sp = to_uint64(user_sp);
    const uint64_t status = riscv::csrr(riscv::registers::sstatus);
    frame->sstatus = (status & ~(riscv::csr::sstatus::SPP | riscv::csr::sstatus::SIE)) |
                     riscv::csr::sstatus::SPIE;

    m_context.ra = reinterpret_cast<uintptr_t>(&user_thread_trampoline);
    m_context.sp = to_uint64(frame_va);
}

Thread::~Thread() noexcept {
    SEELE_ASSERT(!m_sched_link.is_linked(), "proc: destroying thread still on a scheduler queue");
    SEELE_ASSERT(!m_proc_link.is_linked(), "proc: destroying thread still attached to a process");
}

}  // namespace proc
