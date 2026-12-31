#include "proc/process.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <string.h>

#include "arch/riscv.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "fs/vfs.h"
#include "mm/heap.h"
#include "mm/vm.h"
#include "proc/process_manager.h"
#include "sched/schedule.h"
#include "util/lock_guard.h"
#include "util/unique_ptr.h"

static_assert(sizeof(proc::Process) <= heap::MAX_SIZE,
              "proc::Process must fit in one kernel heap size class");

namespace proc {

AddressSpace AddressSpace::borrow_kernel(Paddr kernel_pt) noexcept {
    SEELE_ASSERT(!is_null(kernel_pt), "proc: null kernel pagetable");
    return AddressSpace{kernel_pt};
}

AddressSpace AddressSpace::own_user(vm::UniquePageTable user_pt) noexcept {
    SEELE_ASSERT(static_cast<bool>(user_pt) && user_pt.get() != vm::k::pagetable(),
                 "proc: AddressSpace::own_user() requires a private user pagetable");
    return AddressSpace{std::move(user_pt)};
}

uint64_t AddressSpace::satp() const noexcept {
    const Paddr pt = pagetable();
    return is_null(pt) ? 0 : vm::make_satp(pt);
}

void AddressSpace::reset() noexcept {
    m_borrowed = null_paddr();
    m_owned.reset();
}

vfs_context root_vfs() noexcept {
    return make_vfs(fs::root_namespace());
}

vfs_context make_vfs(RefPtr<fs::Namespace> ns) noexcept {
    SEELE_ASSERT(static_cast<bool>(ns), "proc: make_vfs() requires a non-null Namespace");
    RefPtr<fs::Chan> root = ns->root();
    SEELE_ASSERT(static_cast<bool>(root), "proc: make_vfs() namespace has null root");
    return vfs_context{std::move(ns), std::move(root)};
}

ProcessHandle Process::create(vm::UniquePageTable pagetable,
                              std::string_view name,
                              UniquePtr<FdTable> fds,
                              vfs_context vfs) noexcept {
    SEELE_ASSERT(static_cast<bool>(fds), "proc: Process::create() requires a non-null FdTable");
    SEELE_ASSERT(static_cast<bool>(vfs.ns) && static_cast<bool>(vfs.cwd),
                 "proc: Process::create() requires non-null VFS ns and cwd");

    const Paddr root_pa = pagetable.get();
    AddressSpace space = AddressSpace::own_user(std::move(pagetable));
    const Pid pid = detail::alloc_pid();

    Process* const created =
        new Process{pid, std::move(space), name, std::move(fds), std::move(vfs)};

    LOG_INFO("proc: create user process pid {} name '{}' at {}, pagetable {}",
             pid,
             created->name(),
             vaddr(created),
             root_pa);

    return ProcessHandle::adopt(created);
}

Process::Process(Pid pid,
                 AddressSpace address_space,
                 std::string_view name,
                 UniquePtr<FdTable> fds,
                 vfs_context vfs) noexcept :
    m_pid(pid), m_address_space(std::move(address_space)),
    m_ns(pid != KERNEL_PID ? std::move(vfs.ns) : RefPtr<fs::Namespace>{}),
    m_cwd(pid != KERNEL_PID ? std::move(vfs.cwd) : RefPtr<fs::Chan>{}),
    m_state(pid == KERNEL_PID ? ProcessState::Alive : ProcessState::Created),
    m_fds(pid != KERNEL_PID ? std::move(fds) : UniquePtr<FdTable>{}) {
    const size_t copy_len =
        (name.size() < uapi::PROC_NAME_MAX - 1) ? name.size() : (uapi::PROC_NAME_MAX - 1);
    if(copy_len > 0) {
        memcpy(m_name, name.data(), copy_len);
    }
    m_name[copy_len] = '\0';
    m_name_len = copy_len;
}

Process::~Process() noexcept {
    SEELE_ASSERT(!m_manager_node.is_linked(), "proc: destroying still-registered process");
    SEELE_ASSERT(m_threads.empty(),
                 "proc: destroying process pid {} with {} attached thread(s)",
                 m_pid,
                 m_threads.size());
    SEELE_ASSERT(m_active_threads == 0,
                 "proc: destroying process pid {} with {} active thread(s)",
                 m_pid,
                 m_active_threads);
}

void Process::cleanup_vfs_and_fds() noexcept {
    if(m_fds) {
        m_fds->clear();
    }
    RefPtr<fs::Chan> old_cwd{};
    RefPtr<fs::Namespace> old_ns{};
    {
        LockGuard guard{m_lock};
        old_cwd = std::move(m_cwd);
        old_ns = std::move(m_ns);
    }
}

void Process::on_zero_refs() noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: kernel process ref_count reached zero");
    SEELE_ASSERT(!m_manager_node.is_linked(), "proc: destroying still-registered process");

    if(m_state == ProcessState::Created) {
        SEELE_ASSERT(m_threads.empty() && m_active_threads == 0,
                     "proc: unstarted process pid {} has attached/active threads",
                     m_pid);
        SEELE_ASSERT(Spinlock::held_depth() == 0 && riscv::is_intr_on(),
                     "proc: destroying unstarted pid {} in non-sleepable context",
                     m_pid);
        m_address_space.reset();
        cleanup_vfs_and_fds();
    } else {
        SEELE_ASSERT(m_state == ProcessState::Exited,
                     "proc: destroying process pid {} in state {}",
                     m_pid,
                     static_cast<uint32_t>(m_state));
    }

    SEELE_ASSERT((!m_fds || m_fds->count() == 0) && !m_ns && !m_cwd,
                 "proc: destroying process pid {} with unreleased fds/VFS context",
                 m_pid);
    LOG_DEBUG("proc: destroy pid {} ({})", m_pid, vaddr(this));
    delete this;
}

RefPtr<fs::Namespace> Process::ns() const noexcept {
    LockGuard guard{m_lock};
    return m_ns;
}

RefPtr<fs::Chan> Process::cwd() const noexcept {
    LockGuard guard{m_lock};
    return m_cwd;
}

vfs_context Process::vfs() const noexcept {
    LockGuard guard{m_lock};
    return vfs_context{m_ns, m_cwd};
}

void Process::set_cwd(RefPtr<fs::Chan> next) noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: cannot set cwd on kernel process (pid 0)");
    RefPtr<fs::Chan> dropped{};
    {
        LockGuard guard{m_lock};
        if(m_state == ProcessState::Created || m_state == ProcessState::Alive) {
            dropped = std::move(m_cwd);
            m_cwd = std::move(next);
        } else {
            dropped = std::move(next);
        }
    }
}

void Process::set_vfs(vfs_context next) noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: cannot set VFS context on kernel process (pid 0)");
    SEELE_ASSERT(static_cast<bool>(next.ns) && static_cast<bool>(next.cwd),
                 "proc: set_vfs() requires non-null VFS ns and cwd");
    RefPtr<fs::Namespace> dropped_ns{};
    RefPtr<fs::Chan> dropped_cwd{};
    {
        LockGuard guard{m_lock};
        if(m_state == ProcessState::Created || m_state == ProcessState::Alive) {
            dropped_ns = std::move(m_ns);
            dropped_cwd = std::move(m_cwd);
            m_ns = std::move(next.ns);
            m_cwd = std::move(next.cwd);
        } else {
            dropped_ns = std::move(next.ns);
            dropped_cwd = std::move(next.cwd);
        }
    }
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

Process::attached_kernel_thread
    Process::attach_kernel_thread(void (*entry)(), void (*bind_locked)(Thread&) noexcept) noexcept {
    SEELE_ASSERT(is_kernel(), "proc: attach_kernel_thread() requires kernel process (pid 0)");
    SEELE_ASSERT(entry != nullptr, "proc: attach_kernel_thread() with null entry");
    SEELE_ASSERT(bind_locked != nullptr, "proc: attach_kernel_thread() with null bind callback");

    UniquePtr<Thread> created{
        new Thread{ProcessHandle::retain(this), entry}
    };
    const Tid tid = created->tid();
    const Vaddr kstack_base = created->kstack().base();
    const Vaddr kstack_top = created->kstack().top();

    Thread* raw = nullptr;
    size_t live_threads = 0;
    {
        LockGuard guard{m_lock};
        raw = created.release();
        m_threads.push_back(raw);
        live_threads = m_threads.size();
        bind_locked(*raw);
    }

    LOG_DEBUG("proc: kernel thread tid {} (live={} in pid {}), kstack [{}, {})",
              tid,
              live_threads,
              m_pid,
              kstack_base,
              kstack_top);

    return attached_kernel_thread{raw, tid};
}

Tid Process::spawn_kernel_thread(void (*entry)()) noexcept {
    return attach_kernel_thread(entry, [](Thread& thread) noexcept { sched::enqueue(&thread); })
        .tid;
}

Tid Process::start(Vaddr entry_pc, Vaddr user_sp, uint64_t arg) noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: start() requires a user process");
    SEELE_ASSERT(to_uint64(user_sp) % 16 == 0,
                 "proc: user stack pointer {} is not 16-byte aligned",
                 user_sp);

    UniquePtr<Thread> created{
        new Thread{ProcessHandle::retain(this), entry_pc, user_sp, arg}
    };
    const Tid tid = created->tid();

    struct StartContext {
        Process* self;
        UniquePtr<Thread>* thread;
    };

    StartContext ctx{this, &created};

    detail::register_process(
        *this,
        [](void* raw_ctx) noexcept {
            auto* const c = static_cast<StartContext*>(raw_ctx);
            Process& self = *c->self;
            LockGuard guard{self.m_lock};
            SEELE_ASSERT(self.m_state == ProcessState::Created,
                         "proc: start() called on pid {} in state {}",
                         self.m_pid,
                         static_cast<uint32_t>(self.m_state));
            Thread* const raw = c->thread->release();
            self.m_threads.push_back(raw);
            self.m_active_threads = 1;
            self.m_state = ProcessState::Alive;
            sched::enqueue(raw);
        },
        &ctx);

    LOG_DEBUG("proc: started user process pid {} tid {}, entry {}, usp {}",
              m_pid,
              tid,
              entry_pc,
              user_sp);

    return tid;
}

std::optional<Tid> Process::spawn_user_thread(Vaddr entry_pc,
                                              Vaddr user_sp,
                                              uint64_t arg) noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: spawn_user_thread() requires a user process");
    SEELE_ASSERT(to_uint64(user_sp) % 16 == 0,
                 "proc: user stack pointer {} is not 16-byte aligned",
                 user_sp);

    // Declared outside `m_lock` so failing to attach destroys `created` (and
    // drops its `ProcessHandle`) only after releasing `m_lock`.
    UniquePtr<Thread> created{
        new Thread{ProcessHandle::retain(this), entry_pc, user_sp, arg}
    };
    const Tid tid = created->tid();

    size_t live_threads = 0;
    {
        LockGuard guard{m_lock};
        SEELE_ASSERT(m_state != ProcessState::Created,
                     "proc: spawn_user_thread() called before start() on pid {}",
                     m_pid);
        if(m_state == ProcessState::Alive) {
            Thread* const raw = created.release();
            m_threads.push_back(raw);
            ++m_active_threads;
            live_threads = m_threads.size();
            sched::enqueue(raw);
        }
    }
    if(created) {
        return std::nullopt;
    }

    LOG_DEBUG("proc: spawned user thread tid {} (live={} in pid {}), entry {}, usp {}",
              tid,
              live_threads,
              m_pid,
              entry_pc,
              user_sp);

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
        if(m_state == ProcessState::Created || m_state == ProcessState::Alive) {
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
        // Only an unstarted `Created` process completes exit here; started
        // processes transition to `Exited` in `reap_thread()`.
        SEELE_ASSERT(!m_manager_node.is_linked(),
                     "proc: terminate() completed exit on registered pid {}",
                     m_pid);
        cleanup_vfs_and_fds();
        m_exited.count_down();
    }
}

void Process::retire_current_thread() noexcept {
    SEELE_ASSERT(!is_kernel(), "proc: cannot retire kernel thread");
    SEELE_ASSERT(Spinlock::held_depth() == 0,
                 "proc: retire_current_thread() while holding a spinlock");
    SEELE_ASSERT(riscv::is_intr_on(), "proc: retire_current_thread() with interrupts disabled");

    bool last_active = false;
    {
        LockGuard guard{m_lock};
        SEELE_ASSERT(m_active_threads > 0,
                     "proc: retire_current_thread() underflow on pid {}",
                     m_pid);
        --m_active_threads;
        if(m_active_threads == 0) {
            last_active = true;
            if(m_state == ProcessState::Alive) {
                m_state = ProcessState::Exiting;
                m_exit_status = exit_status{0, 0};
            }
        }
    }

    if(last_active) {
        cleanup_vfs_and_fds();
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
    const Thread* const current = sched::current();
    SEELE_ASSERT(current != nullptr && &current->process() != this,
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

    // Declared first so reverse-order destruction destroys `dead` last: its
    // `ProcessHandle` keeps `this` alive through address-space reclamation,
    // fd cleanup, and latch wakeup, and destroys a detached process when
    // the last thread's reference drops at function exit.
    UniquePtr<Thread> owned_dead{dead};

    // Return the kernel stack slot before opening `m_exited` so callers woken
    // from `wait()` observe the recycled slot immediately.
    owned_dead->reclaim_stack();

    AddressSpace reclaimed_as{};
    bool became_exited = false;

    {
        LockGuard guard{m_lock};
        m_threads.erase(owned_dead.get());
        became_exited = try_complete_exit_locked(reclaimed_as);
    }

    // `satp` has already switched away from this process before `reap_thread()`
    // ran, and no other thread remains in this process when `reclaimed_as` is
    // populated. Fd/VFS cleanup already ran in `retire_current_thread()`
    // with interrupts enabled before `sched::exit_current()`.
    reclaimed_as.reset();

    if(became_exited) {
        // `owned_dead` keeps `this` alive while the table's strong reference
        // drops, so `m_exited.count_down()` always completes before
        // `on_zero_refs()`.
        ProcessHandle table_ref = detail::unregister_process(*this);
        table_ref.reset();
        m_exited.count_down();
    }
}

[[noreturn]] void exit_current_thread() noexcept {
    SEELE_ASSERT(riscv::is_intr_on(), "proc: exit_current_thread() with interrupts disabled");
    Thread* const current = sched::current();
    SEELE_ASSERT(current != nullptr, "proc: exit_current_thread() without current thread");
    Process& owner = current->process();
    SEELE_ASSERT(!owner.is_kernel(), "proc: cannot exit kernel thread via user exit");

    owner.retire_current_thread();

    riscv::intr_off();
    sched::exit_current();
}

[[noreturn]] void exit_current_process(int64_t code, uint64_t fault_cause) noexcept {
    SEELE_ASSERT(riscv::is_intr_on(), "proc: exit_current_process() with interrupts disabled");
    Thread* const current = sched::current();
    SEELE_ASSERT(current != nullptr, "proc: exit_current_process() without current thread");
    Process& owner = current->process();
    SEELE_ASSERT(!owner.is_kernel(), "proc: cannot exit kernel process (pid 0)");

    owner.terminate(code, fault_cause);
    owner.retire_current_thread();

    riscv::intr_off();
    sched::exit_current();
}

void reap_thread(Thread* dead) noexcept {
    SEELE_ASSERT(dead != nullptr, "proc::reap_thread(nullptr)");
    SEELE_ASSERT(!riscv::is_intr_on(), "proc::reap_thread() with interrupts enabled");
    SEELE_ASSERT(Spinlock::held_depth() == 0, "proc::reap_thread() while holding a spinlock");
    SEELE_ASSERT(dead != sched::current(), "proc::reap_thread(): cannot reap current thread");

    dead->process().reap_thread(dead);
}

}  // namespace proc
