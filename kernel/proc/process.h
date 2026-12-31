#pragma once

// Process abstraction (`Process`), RAII address-space owner (`AddressSpace`),
// and reference-counted handle (`ProcessHandle = RefPtr<Process>`).
//
// `PID 0` is the single kernel-lifetime system process (`kernel_proc()`),
// borrowing the shared kernel root page table (`vm::k::pagetable()`). User
// processes (`PID >= 1`) own a private Sv39 user address space, a unified
// 0-based `FdTable`, VFS namespace/cwd references, track all of their
// threads in `m_threads`, support multi-threaded U-mode execution with
// cooperative exit, and are lifetime-managed via `RefPtr<Process>`.
//
// Ownership invariant:
// - `Process::create()` allocates an unregistered user process in
//   `ProcessState::Created` (allocating its PID from `ProcessManager`).
// - `Process::start()` atomically transitions `Created -> Alive`, enqueues the
//   initial user thread, and registers a strong `ProcessHandle` in
//   `ProcessManager` under `ProcessManager::m_lock -> Process::m_lock ->
//   scheduler lock`.
// - Every `Thread` holds a strong `ProcessHandle` (`RefPtr<Process>`) to its
//   `Process`, keeping detached user processes (such as the initial shell)
//   alive until their last thread is reaped in `Process::reap_thread()`.
// - All threads (kernel, idle, and user) are created and bound/enqueued
//   atomically under `Process::m_lock` via `sched::start_hart()` /
//   `spawn_kernel_thread()` / `start()` / `spawn_user_thread()` (no unstarted
//   `Created` or unbound threads sit in `m_threads`), preventing any reference
//   cycle between `Process` and `Thread` and ensuring `sched::wake()` /
//   `sched::interrupt()` never observe `UNBOUND_HART`.
// - Every user thread calls `retire_current_thread()` in interrupts-enabled
//   thread context before `sched::exit_current()`. When `m_active_threads`
//   drops to zero, the retiring thread synchronously cleans up `m_fds`,
//   `m_cwd`, and `m_ns` outside any spinlock so `reap_thread()` (`SIE == 0` /
//   possibly in `idle`) never invokes sleepable `FsMutex::lock()`.
// - When `reap_thread()` transitions a started process to `Exited`, it
//   unregisters the process from `ProcessManager` and drops the table's strong
//   reference before signaling `m_exited`. Pre-start cancellation can either
//   call `terminate()` (`Created -> Exited`, waking any waiter) or simply drop
//   the final `ProcessHandle` of an unregistered `Created` process in
//   interrupts-enabled, lock-free context.
// - `Process::on_zero_refs()` reclaims an unregistered `Created` process
//   directly (freeing its address space, fds, and VFS refs), and asserts
//   `m_state == ProcessState::Exited` for any started process so `Alive` or
//   `Exiting` processes can never be destroyed prematurely.
//
// Lock order: `ProcessManager::m_lock` -> `Process::m_lock` -> per-hart scheduler lock.
// `FdTable::m_lock` is a strict leaf lock (never nests with other locks or
// drops references while held). `Latch::m_lock` and memory/page-table/fd/VFS
// reclamation always run outside `Process::m_lock`.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "concurrency/latch.h"
#include "concurrency/spinlock.h"
#include "diag/panic.h"
#include "fs/chan.h"
#include "fs/namespace.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "proc/fd_table.h"
#include "proc/thread.h"
#include "sched/sleep_mode.h"
#include "uapi/syscall.h"
#include "util/list.h"
#include "util/lock_guard.h"
#include "util/rbtree.h"
#include "util/ref_ptr.h"
#include "util/unique_ptr.h"

namespace sched {
[[noreturn]] void start_hart(void (*idle_entry)()) noexcept;
}  // namespace sched

namespace proc {

class Process;
class ProcessManager;

// Monotonic process identifier (`0` is reserved for the kernel system process).
using Pid = uint64_t;
constexpr Pid KERNEL_PID = 0;

// Lifecycle state of a process. `PID 0` remains `Alive` forever.
// `Alive`/`Exiting`/`Exited` values match `uapi::ProcState` wire encoding;
// `Created` is internal and never appears in `ProcessManager`.
enum class ProcessState : uint32_t {
    Alive = 0,    // started and running
    Exiting = 1,  // termination reason recorded; waiting for active thread(s) to exit
    Exited = 2,   // all threads detached/reaped (or unstarted terminate), user AS freed
    Created = 3,  // allocated by Process::create(), not yet started or registered
};

// Final termination status of a user process.
struct exit_status {
    int64_t code = 0;          // status passed to EXIT_GROUP / terminate(), or -1 on user fault
    uint64_t fault_cause = 0;  // 0 on normal exit; scause on unhandled user fault
};

// Consistent snapshot of a process's lifecycle state and attached thread count.
struct process_state_snapshot {
    ProcessState state = ProcessState::Alive;
    size_t thread_count = 0;
};

// RAII wrapper for a process's Sv39 root page table.
//
// User processes own their private root page table (`own_user()`) and reclaim
// all user mappings + root page table on `reset()` or destruction. The kernel
// system process borrows `vm::k::pagetable()` (`borrow_kernel()`) and never
// frees it.
class AddressSpace {
public:
    constexpr AddressSpace() noexcept = default;
    ~AddressSpace() noexcept = default;

    AddressSpace(const AddressSpace&) = delete;
    AddressSpace& operator= (const AddressSpace&) = delete;

    AddressSpace(AddressSpace&& other) noexcept :
        m_owned(std::move(other.m_owned)),
        m_borrowed(std::exchange(other.m_borrowed, null_paddr())) {}

    AddressSpace& operator= (AddressSpace&& other) noexcept {
        if(this != &other) {
            m_owned = std::move(other.m_owned);
            m_borrowed = std::exchange(other.m_borrowed, null_paddr());
        }
        return *this;
    }

    [[nodiscard]] static AddressSpace borrow_kernel(Paddr kernel_pt) noexcept;
    [[nodiscard]] static AddressSpace own_user(vm::UniquePageTable user_pt) noexcept;

    // Idempotently reclaim an owned user address space. Caller must ensure no
    // hart is actively executing with `satp == satp()`.
    void reset() noexcept;

    [[nodiscard]] Paddr pagetable() const noexcept {
        return m_owned ? m_owned.get() : m_borrowed;
    }

    [[nodiscard]] uint64_t satp() const noexcept;

private:
    explicit AddressSpace(Paddr borrowed) noexcept : m_borrowed(borrowed) {}

    explicit AddressSpace(vm::UniquePageTable owned) noexcept : m_owned(std::move(owned)) {}

    vm::UniquePageTable m_owned{};
    Paddr m_borrowed = null_paddr();
};

// Snapshot or initial configuration of a user process's mount namespace and
// working directory.
struct vfs_context {
    RefPtr<fs::Namespace> ns{};
    RefPtr<fs::Chan> cwd{};
};

// Return the default root VFS context `{fs::root_namespace(), root->root()}`.
// Precondition: `fs::init()` has completed.
[[nodiscard]] vfs_context root_vfs() noexcept;

// Build a VFS context rooted at `ns` (`{ns, ns->root()}`).
// Precondition: `ns` and `ns->root()` are non-null.
[[nodiscard]] vfs_context make_vfs(RefPtr<fs::Namespace> ns) noexcept;

// One process: PID, Sv39 address space, owned thread list, synchronized exit
// state, and one-shot exit completion latch.
class Process : public RefCounted<Process> {
public:
    // Allocate a new unregistered user process in `ProcessState::Created`
    // around private root `pagetable` (from `vm::create_process_pagetable()`),
    // assigning the next monotonic PID (`>= 1`), recording `name`, taking
    // ownership of `fds` (defaulting to a fresh empty `FdTable`), and attaching
    // `vfs` (defaulting to `root_vfs()`). Preconditions: `pagetable`, `fds`,
    // `vfs.ns`, and `vfs.cwd` are all non-null. Dropping the final handle
    // before `start()` automatically reclaims all resources (must drop with
    // interrupts enabled and no spinlock held). Panics on heap OOM.
    [[nodiscard]] static ProcessHandle create(vm::UniquePageTable pagetable,
                                              std::string_view name = "",
                                              UniquePtr<FdTable> fds = make_unique<FdTable>(),
                                              vfs_context vfs = root_vfs()) noexcept;

    ~Process() noexcept;

    Process(const Process&) = delete;
    Process& operator= (const Process&) = delete;
    Process(Process&&) = delete;
    Process& operator= (Process&&) = delete;

    [[nodiscard]] Pid pid() const noexcept {
        return m_pid;
    }

    [[nodiscard]] std::string_view name() const noexcept {
        return std::string_view{m_name, m_name_len};
    }

    [[nodiscard]] bool is_kernel() const noexcept {
        return m_pid == KERNEL_PID;
    }

    [[nodiscard]] FdTable& fds() noexcept {
        SEELE_ASSERT(m_fds != nullptr, "proc: kernel process has no FdTable");
        return *m_fds;
    }

    [[nodiscard]] const FdTable& fds() const noexcept {
        SEELE_ASSERT(m_fds != nullptr, "proc: kernel process has no FdTable");
        return *m_fds;
    }

    [[nodiscard]] RefPtr<fs::Namespace> ns() const noexcept;
    [[nodiscard]] RefPtr<fs::Chan> cwd() const noexcept;
    [[nodiscard]] vfs_context vfs() const noexcept;

    // Replace `m_cwd` if `Created` or `Alive` (dropping the replaced reference
    // outside `m_lock`).
    void set_cwd(RefPtr<fs::Chan> next) noexcept;

    // Atomically replace `m_ns` and `m_cwd` if `Created` or `Alive` (dropping
    // the replaced references outside `m_lock`). Precondition: `next.ns` and
    // `next.cwd` are non-null.
    void set_vfs(vfs_context next) noexcept;

    [[nodiscard]] Paddr pagetable() const noexcept;

    // Encoded Sv39 `satp` value (0 once reclaimed on exit).
    [[nodiscard]] uint64_t satp() const noexcept;

    [[nodiscard]] ProcessState state() const noexcept;

    [[nodiscard]] process_state_snapshot snapshot_state() const noexcept;

    [[nodiscard]] bool is_exiting() const noexcept {
        const ProcessState s = state();
        return s == ProcessState::Exiting || s == ProcessState::Exited;
    }

    // Atomically create a kernel thread, attach it to `PID 0`, and enqueue it
    // on the current hart under `m_lock`, returning its `Tid`. Requires
    // `is_kernel()` and `vm::enable()`. Panics on resource exhaustion.
    [[nodiscard]] Tid spawn_kernel_thread(void (*entry)()) noexcept;

    // Atomically transition this user process `Created -> Alive`, enqueue its
    // initial user-mode thread on the current hart (`user_sp` 16-byte aligned,
    // initial `a0 == arg`), and register a strong reference in `ProcessManager`.
    // Returns the initial `Tid`. Requires `!is_kernel()`, `vm::enable()`, and
    // `state() == ProcessState::Created`.
    [[nodiscard]] Tid start(Vaddr entry_pc, Vaddr user_sp, uint64_t arg = 0) noexcept;

    // Atomically create and enqueue an additional user-mode thread on the
    // current hart with `user_sp` 16-byte aligned and initial `a0 == arg`.
    // Returns its `Tid`, or `std::nullopt` if the process is already
    // `Exiting`/`Exited`. Requires `!is_kernel()`, `vm::enable()`, and that
    // `start()` has already been called.
    [[nodiscard]] std::optional<Tid> spawn_user_thread(Vaddr entry_pc,
                                                       Vaddr user_sp,
                                                       uint64_t arg = 0) noexcept;

    // Number of threads currently attached to this process.
    [[nodiscard]] size_t thread_count() const noexcept;

    // Visit every thread currently attached to this process while holding
    // `m_lock`. If `fn(const Thread&)` returns `bool`, returning `false` stops
    // iteration early. Callback must not sleep or re-enter `Process` or
    // `ProcessManager`.
    template <typename Fn>
    void for_each_thread(Fn&& fn) const noexcept {
        LockGuard guard{m_lock};
        for(const Thread& t: m_threads) {
            if constexpr(std::is_same_v<decltype(fn(t)), bool>) {
                if(!fn(t)) {
                    return;
                }
            } else {
                fn(t);
            }
        }
    }

    // Find thread `tid` under `m_lock` and invoke `fn(const Thread&)` while
    // holding `m_lock`. Returns true if found, false otherwise.
    template <typename Fn>
    [[nodiscard]] bool with_thread(Tid tid, Fn&& fn) const noexcept {
        bool found = false;
        for_each_thread([&](const Thread& t) noexcept {
            if(t.tid() == tid) {
                fn(t);
                found = true;
                return false;
            }
            return true;
        });
        return found;
    }

    // Request termination of this user process with `(code, fault_cause)`.
    // First termination reason wins (`Created`/`Alive -> Exiting`); active
    // threads observe `is_exiting()` and retire at their next U-mode
    // entry/return boundary. For an unstarted `Created` process, transitions
    // immediately to `Exited`, frees the user address space, clears fds/VFS
    // refs, and wakes `wait()` callers. Must not be called on `PID 0`.
    void terminate(int64_t code, uint64_t fault_cause = 0) noexcept;

    // Retire the calling user thread before `sched::exit_current()`. Must run
    // in interrupts-enabled non-idle context with no spinlocks held. When the
    // last active thread retires, transitions `Alive -> Exiting` (`{0, 0}`) and
    // synchronously clears `m_fds`, `m_cwd`, and `m_ns` outside `m_lock`.
    void retire_current_thread() noexcept;

    // Block the calling non-idle thread until this process reaches
    // `ProcessState::Exited` and return its final `exit_status`. Requires local
    // interrupts enabled, no spinlock held, and a caller outside this process.
    // Note: on SMP, if the last thread is reaped on another hart, `wait()` may
    // return just before that hart destroys the thread and releases its
    // `ProcessHandle`.
    [[nodiscard]] exit_status wait() noexcept;

    // Killable / interruptible variants of wait(). Return the final
    // `exit_status` once `Exited`, or `std::nullopt` if interrupted before the
    // target process exits.
    [[nodiscard]] std::optional<exit_status> wait_killable() noexcept;
    [[nodiscard]] std::optional<exit_status> wait_interruptible() noexcept;

    // Non-blocking check: returns the final `exit_status` once `Exited`, or
    // `std::nullopt` while still `Alive`/`Exiting`.
    [[nodiscard]] std::optional<exit_status> try_status() noexcept;

private:
    friend class RefCounted<Process>;
    friend class ProcessManager;
    friend void reap_thread(Thread* dead) noexcept;
    friend void sched::start_hart(void (*idle_entry)()) noexcept;

    struct attached_kernel_thread {
        Thread* thread = nullptr;
        Tid tid = INVALID_TID;
    };

    [[nodiscard]] attached_kernel_thread
        attach_kernel_thread(void (*entry)(), void (*bind_locked)(Thread&) noexcept) noexcept;

    Process(Pid pid,
            AddressSpace address_space,
            std::string_view name,
            UniquePtr<FdTable> fds,
            vfs_context vfs) noexcept;

    void on_zero_refs() noexcept;
    void cleanup_vfs_and_fds() noexcept;
    [[nodiscard]] bool try_complete_exit_locked(AddressSpace& reclaimed_as) noexcept;
    void reap_thread(Thread* dead) noexcept;
    [[nodiscard]] std::optional<exit_status> wait_impl(sched::SleepMode mode) noexcept;

    // Immutable after construction.
    const Pid m_pid;
    char m_name[uapi::PROC_NAME_MAX]{};
    size_t m_name_len = 0;

    // Guarded by `m_lock` (`mutable` so `const` observers called from
    // `proc::for_each` / `proc::find_if` can synchronize reads).
    mutable Spinlock m_lock{};
    AddressSpace m_address_space;
    Thread::ProcList m_threads{};
    RefPtr<fs::Namespace> m_ns{};
    RefPtr<fs::Chan> m_cwd{};
    size_t m_active_threads = 0;
    ProcessState m_state = ProcessState::Alive;
    exit_status m_exit_status{};

    // Self-synchronized per-process fd table (`nullptr` for `PID 0`).
    UniquePtr<FdTable> m_fds{};

    // Self-synchronized completion latch (signaled outside `m_lock`).
    Latch m_exited{};

    // Guarded by `ProcessManager`'s lock.
    IntrusiveRbNode<Process> m_manager_node{};

public:
    struct PidKey {
        [[nodiscard]] constexpr Pid operator() (const Process& proc) const noexcept {
            return proc.pid();
        }
    };

    using ManagerTree = IntrusiveRbTree<Process, PidKey, &Process::m_manager_node>;
};

// Terminate only the calling user thread. If this is the last attached thread
// of an `Alive` process, the process transitions to `Exited` with default
// `exit_status{0, 0}`; otherwise the process remains `Alive`. Never returns;
// must not be called from `PID 0`.
[[noreturn]] void exit_current_thread() noexcept;

// Terminate the current user process with `(code, fault_cause)` and retire the
// current thread. First termination reason wins (`Alive -> Exiting`). Never
// returns; must not be called from `PID 0`.
[[noreturn]] void exit_current_process(int64_t code, uint64_t fault_cause = 0) noexcept;

// Reclaim a retired thread after switching off its kernel stack and address
// space. `dead` must be non-null and not executing on any hart; must be called
// with local interrupts disabled and no spinlock held.
void reap_thread(Thread* dead) noexcept;

}  // namespace proc
