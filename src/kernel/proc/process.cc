#include "proc/process.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <string.h>

#include "console.h"
#include "hart.h"
#include "panic.h"
#include "riscv.h"
#include "concurrency/lock_guard.h"
#include "mm/heap.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "proc/process_manager.h"
#include "sched/schedule.h"

static_assert(sizeof(proc::Process) <= heap::MAX_SIZE,
              "proc::Process must fit in one kernel heap size class");

namespace proc {

AddressSpace AddressSpace::borrow_kernel(Paddr kernel_pt) noexcept {
    SEELE_ASSERT(!is_null(kernel_pt), "proc: null kernel pagetable");
    return AddressSpace{kernel_pt, false};
}

AddressSpace AddressSpace::own_user(Paddr user_pt) noexcept {
    SEELE_ASSERT(!is_null(user_pt) && user_pt != vm::k::pagetable(),
                 "proc: AddressSpace::own_user() requires a private user pagetable");
    return AddressSpace{user_pt, true};
}

uint64_t AddressSpace::satp() const noexcept {
    return is_null(m_pagetable) ? 0 : vm::make_satp(m_pagetable);
}

void AddressSpace::reset() noexcept {
    if(!m_owned || is_null(m_pagetable)) {
        m_pagetable = null_paddr();
        m_owned = false;
        return;
    }

    const Paddr pt = m_pagetable;
    m_pagetable = null_paddr();
    m_owned = false;

    SEELE_ASSERT(riscv::csrr(riscv::registers::satp) != vm::make_satp(pt),
                 "proc: reclaiming address space while still active on this hart");
    vm::u::destroy_mappings(pt);
    phymem::free(pt);
}

Process::Process(Pid pid, AddressSpace address_space, std::string_view name) noexcept :
    m_pid(pid), m_address_space(std::move(address_space)) {
    const size_t copy_len =
        (name.size() < uapi::PROC_NAME_MAX - 1) ? name.size() : (uapi::PROC_NAME_MAX - 1);
    if(copy_len > 0) {
        memcpy(m_name, name.data(), copy_len);
    }
    m_name[copy_len] = '\0';
    m_name_len = copy_len;
}

Process::~Process() noexcept {
    SEELE_ASSERT(!m_manager_link.is_linked(), "proc: destroying still-registered process");
    SEELE_ASSERT(m_threads.empty(),
                 "proc: destroying process pid {} with {} attached thread(s)",
                 m_pid,
                 m_threads.size());
}

void Process::on_zero_refs() noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: kernel process ref_count reached zero");
    m_handles.clear();
    detail::unregister_process(*this);
    LOG_DEBUG("proc: destroy pid {} ({:#018x})", m_pid, to_uint64(vaddr(this)));
    delete this;
}

Paddr Process::pagetable() const noexcept {
    LockGuard guard{m_lock};
    return m_address_space.pagetable();
}

uint64_t Process::satp() const noexcept {
    LockGuard guard{m_lock};
    return m_address_space.satp();
}

ProcessState Process::state() const noexcept {
    LockGuard guard{m_lock};
    return m_state;
}

process_state_snapshot Process::snapshot_state() const noexcept {
    LockGuard guard{m_lock};
    return process_state_snapshot{m_state, m_threads.size()};
}

size_t Process::thread_count() const noexcept {
    LockGuard guard{m_lock};
    return m_threads.size();
}

Thread* Process::create_kernel_thread(void (*entry)()) noexcept {
    SEELE_ASSERT(is_kernel(), "proc: create_kernel_thread() requires kernel process (pid 0)");
    SEELE_ASSERT(entry != nullptr, "proc: create_kernel_thread() with null entry");

    Thread* const created = new Thread{ProcessHandle::retain(this), entry};

    size_t live_threads = 0;
    {
        LockGuard guard{m_lock};
        m_threads.push_back(created);
        live_threads = m_threads.size();
    }

    LOG_DEBUG("proc: kernel thread tid {} (live={} in pid {}), kstack [{:#018x}, {:#018x})",
              created->tid(),
              live_threads,
              m_pid,
              to_uint64(created->kstack().base()),
              to_uint64(created->kstack().top()));

    return created;
}

Tid Process::spawn_kernel_thread(void (*entry)()) noexcept {
    Thread* const created = create_kernel_thread(entry);
    const Tid tid = created->tid();
    sched::enqueue(created);
    return tid;
}

std::optional<Tid> Process::spawn_user_thread(Vaddr entry_pc,
                                              Vaddr user_sp,
                                              uint64_t arg) noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: spawn_user_thread() requires a user process");
    SEELE_ASSERT(to_uint64(user_sp) % 16 == 0,
                 "proc: user stack pointer {:#018x} is not 16-byte aligned",
                 to_uint64(user_sp));

    Thread* const created = new Thread{ProcessHandle::retain(this), entry_pc, user_sp, arg};
    const Tid tid = created->tid();

    size_t live_threads = 0;
    bool attached = false;
    {
        LockGuard guard{m_lock};
        if(m_state == ProcessState::Alive) {
            m_threads.push_back(created);
            live_threads = m_threads.size();
            sched::enqueue(created);
            attached = true;
        }
    }
    if(!attached) {
        delete created;
        return std::nullopt;
    }

    LOG_DEBUG("proc: spawned user thread tid {} (live={} in pid {}), entry {:#018x}, usp {:#018x}",
              tid,
              live_threads,
              m_pid,
              to_uint64(entry_pc),
              to_uint64(user_sp));

    return tid;
}

bool Process::try_complete_exit_locked(AddressSpace& reclaimed_as) noexcept {
    if(is_kernel() || !m_threads.empty() || m_state == ProcessState::Exited) {
        return false;
    }
    reclaimed_as = std::move(m_address_space);
    m_state = ProcessState::Exited;
    return true;
}

void Process::terminate(int64_t code, uint64_t fault_cause) noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: cannot terminate kernel process (pid 0)");

    // Keep `this` alive across address-space reclamation and latch wakeup.
    ProcessHandle keepalive = ProcessHandle::retain(this);

    AddressSpace reclaimed_as{};
    bool became_exited = false;

    {
        LockGuard guard{m_lock};
        if(m_state == ProcessState::Alive) {
            m_state = ProcessState::Exiting;
            m_exit_status = exit_status{code, fault_cause};
            for(Thread& thread: m_threads) {
                sched::interrupt(&thread, sched::InterruptKind::Kill);
            }
        }
        became_exited = try_complete_exit_locked(reclaimed_as);
    }

    reclaimed_as.reset();

    if(became_exited) {
        m_handles.clear();
        m_exited.count_down();
    }
}

exit_status Process::wait() noexcept {
    const std::optional<exit_status> st = wait_impl(sched::SleepMode::Uninterruptible);
    SEELE_ASSERT(st.has_value(), "proc: uninterruptible wait() failed");
    return *st;
}

std::optional<exit_status> Process::wait_killable() noexcept {
    return wait_impl(sched::SleepMode::Killable);
}

std::optional<exit_status> Process::wait_interruptible() noexcept {
    return wait_impl(sched::SleepMode::Interruptible);
}

std::optional<exit_status> Process::wait_impl(sched::SleepMode mode) noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: cannot wait on kernel process (pid 0)");
    const cpu* hart = mycpu();
    SEELE_ASSERT(hart->current != nullptr && &hart->current->process() != this,
                 "proc: process cannot wait on itself");

    // Latch wait synchronizes with the count_down() performed after final
    // m_exit_status publication in reap_thread() or terminate().
    bool ready = false;
    switch(mode) {
        case sched::SleepMode::Uninterruptible:
            m_exited.wait();
            ready = true;
            break;
        case sched::SleepMode::Killable: ready = m_exited.wait_killable(); break;
        case sched::SleepMode::Interruptible: ready = m_exited.wait_interruptible(); break;
    }
    if(!ready) {
        return std::nullopt;
    }
    return m_exit_status;
}

std::optional<exit_status> Process::try_status() noexcept {
    if(!m_exited.try_wait()) {
        return std::nullopt;
    }
    return m_exit_status;
}

void Process::reap_thread(Thread* dead) noexcept {
    SEELE_ASSERT(dead != nullptr && &dead->process() == this,
                 "proc: reap_thread() target does not belong to pid {}",
                 m_pid);

    // Return the kernel stack slot before opening `m_exited` so callers woken
    // from `wait()` observe the recycled slot immediately.
    dead->reclaim_stack();

    AddressSpace reclaimed_as{};
    bool became_exited = false;

    {
        LockGuard guard{m_lock};
        m_threads.erase(dead);
        became_exited = try_complete_exit_locked(reclaimed_as);
    }

    // `satp` has already switched away from this process before `reap_dying()`
    // ran, and no other thread remains in this process when `reclaimed_as` is
    // populated.
    reclaimed_as.reset();

    if(became_exited) {
        m_handles.clear();
        m_exited.count_down();
    }

    // Destroy `dead` last: `dead`'s `ProcessHandle` keeps `this` alive through
    // address-space reclamation, handle cleanup, and latch wakeup, and destroys
    // a detached process when the last thread's reference drops here.
    delete dead;
}

[[noreturn]] void exit_current_thread() noexcept {
    Thread* const current = mycpu()->current;
    SEELE_ASSERT(current != nullptr, "proc: exit_current_thread() without current thread");
    SEELE_ASSERT(!current->process().is_kernel(), "proc: cannot exit kernel thread via user exit");

    riscv::intr_off();
    sched::exit_current();
}

[[noreturn]] void exit_current_process(int64_t code, uint64_t fault_cause) noexcept {
    Thread* const current = mycpu()->current;
    SEELE_ASSERT(current != nullptr, "proc: exit_current_process() without current thread");
    Process& owner = current->process();
    SEELE_ASSERT(!owner.is_kernel(), "proc: cannot exit kernel process (pid 0)");

    owner.terminate(code, fault_cause);

    riscv::intr_off();
    sched::exit_current();
}

void reap_dying() noexcept {
    cpu* const hart = mycpu();
    SEELE_ASSERT(!riscv::is_intr_on(), "proc::reap_dying() with interrupts enabled");
    SEELE_ASSERT(hart->interrupt_depth == 0, "proc::reap_dying() while holding a spinlock");

    Thread* const dead = hart->dying_thread;
    if(dead == nullptr) {
        return;
    }
    hart->dying_thread = nullptr;
    SEELE_ASSERT(dead != hart->current, "proc::reap_dying(): cannot reap current thread");

    dead->process().reap_thread(dead);
}

}  // namespace proc
