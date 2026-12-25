#pragma once

// Global process registry under `namespace proc`.
//
// Manages the kernel-lifetime system process (`PID 0`, constructed via
// placement new into static aligned storage so no heap page or `__cxa_atexit`
// hook is needed), monotonic 64-bit PID allocation, and strong-reference
// registration/unregistration/lookup for started user processes (`PID >= 1`).
// Internal table state and locking live inside `ProcessManager` in
// `process_manager.cc`.
//
// Strong-table invariant:
// - `ProcessManager` owns one strong `ProcessHandle` for every registered
//   entry (`PID 0` permanently; user processes from `Process::start()` until
//   `Process::reap_thread()` transitions them to `ProcessState::Exited`).
// - Lookup (`find()`, `find_if()`) retains directly under the table lock.
// - `unregister_process()` erases under the table lock and returns the table's
//   strong `ProcessHandle` so callers drop it strictly outside the lock.
//
// Lock order: `ProcessManager` lock -> `Process::m_lock` -> `cpu::lock`.

#include <cstddef>
#include <span>
#include <type_traits>

#include "mm/addr.h"
#include "proc/process.h"
#include "uapi/syscall.h"

namespace proc {

namespace detail {

using ProcessVisitor = bool (*)(const Process&, void*) noexcept;
using StartCallback = void (*)(void*) noexcept;

[[nodiscard]] Pid alloc_pid() noexcept;
void register_process(Process& proc, StartCallback on_locked, void* ctx) noexcept;
[[nodiscard]] ProcessHandle unregister_process(Process& proc) noexcept;
[[nodiscard]] ProcessHandle find_if(ProcessVisitor pred, void* ctx) noexcept;
void for_each(ProcessVisitor visitor, void* ctx) noexcept;

}  // namespace detail

// Initialize `PID 0` (`kernel_proc()`) around `kernel_pagetable` and register
// it in the process table. Called once on the boot hart after `vm::enable()`.
void init(Paddr kernel_pagetable) noexcept;

// The single kernel-lifetime system process (`PID 0`).
[[nodiscard]] Process* kernel_proc() noexcept;

// Look up a registered process by `pid`. Returns a strong `ProcessHandle` if
// found, or an empty handle otherwise.
[[nodiscard]] ProcessHandle find(Pid pid) noexcept;

// Find the first registered process satisfying `pred(const Process&)` and
// return a strong `ProcessHandle`, or an empty handle if none matches. `pred`
// runs under the process-table lock and must not sleep or re-enter the table.
template <typename Pred>
[[nodiscard]] ProcessHandle find_if(Pred&& pred) noexcept {
    using Callable = std::remove_reference_t<Pred>;
    return detail::find_if(
        [](const Process& proc, void* ctx) noexcept -> bool {
            return (*static_cast<Callable*>(ctx))(proc);
        },
        const_cast<void*>(static_cast<const void*>(&pred)));
}

// Visit every registered process while holding the process-table lock. If
// `fn(const Process&)` returns `bool`, returning `false` stops traversal early.
// Callback must not sleep, destroy `ProcessHandle`s, or re-enter the table.
template <typename Fn>
void for_each(Fn&& fn) noexcept {
    using Callable = std::remove_reference_t<Fn>;
    detail::for_each(
        [](const Process& proc, void* ctx) noexcept -> bool {
            auto& callback = *static_cast<Callable*>(ctx);
            if constexpr(std::is_same_v<decltype(callback(proc)), bool>) {
                return callback(proc);
            } else {
                callback(proc);
                return true;
            }
        },
        const_cast<void*>(static_cast<const void*>(&fn)));
}

// Total number of registered processes (including `PID 0` after `init()`).
[[nodiscard]] size_t process_count() noexcept;

// Number of registered started user processes (`PID >= 1`, not yet `Exited`).
[[nodiscard]] size_t user_process_count() noexcept;

// Capture a snapshot of up to `out.size()` currently registered processes and
// return the number of records written.
[[nodiscard]] size_t snapshot_processes(std::span<uapi::proc_info> out) noexcept;

}  // namespace proc
