#pragma once

// Global process registry and factory entry points under `namespace proc`.
//
// Manages the kernel-lifetime system process (`PID 0`, constructed via
// placement new into static aligned storage so no heap page or `__cxa_atexit`
// hook is needed) and every registered user `Process` (`PID >= 1`, monotonic
// 64-bit). Internal table state and locking live inside `ProcessManager` in
// `process_manager.cc`.
//
// Lookup (`find()`, `find_if()`) promotes entries via `Process::try_retain()`
// under the process-table lock and returns `ProcessHandle` after releasing it.
// `Process::on_zero_refs()` acquires that lock to unlink before `delete this`,
// so concurrent traversals never observe use-after-free or revive a dying
// process.
//
// Lock order: `ProcessManager` lock -> `Process::m_lock` -> `cpu::lock`.

#include <cstddef>
#include <span>
#include <string_view>
#include <type_traits>

#include "fs/chan.h"
#include "fs/namespace.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "proc/fd_table.h"
#include "proc/process.h"
#include "uapi/syscall.h"
#include "util/ref_ptr.h"
#include "util/unique_ptr.h"

namespace proc {

namespace detail {

using ProcessVisitor = bool (*)(const Process&, void*) noexcept;

[[nodiscard]] ProcessHandle find_if(ProcessVisitor pred, void* ctx) noexcept;
void for_each(ProcessVisitor visitor, void* ctx) noexcept;
void unregister_process(Process& proc) noexcept;

}  // namespace detail

// Initialize `PID 0` (`kernel_proc()`) around `kernel_pagetable` and register
// it in the process table. Called once on the boot hart after `vm::enable()`.
void init(Paddr kernel_pagetable) noexcept;

// The single kernel-lifetime system process (`PID 0`).
[[nodiscard]] Process* kernel_proc() noexcept;

// Allocate a new user process around private root `pagetable` (from
// `vm::create_process_pagetable()`), assign the next monotonic PID (`>= 1`),
// record `name`, attach VFS `ns`/`cwd` (defaulting `ns` to `fs::root_namespace()`
// and `cwd` to `ns->root()`) and optional pre-populated `fds` (defaulting
// to an empty `FdTable`), register it in the global process table, and
// return the initial `ProcessHandle`. Panics on heap OOM.
[[nodiscard]] ProcessHandle create_process(vm::UniquePageTable pagetable,
                                           std::string_view name = "",
                                           RefPtr<fs::Namespace> ns = {},
                                           RefPtr<fs::Chan> cwd = {},
                                           UniquePtr<FdTable> fds = {}) noexcept;

// Look up a process by `pid`. Returns a strong `ProcessHandle` if found and
// still alive (`ref_count() > 0`), or an empty handle otherwise.
[[nodiscard]] ProcessHandle find(Pid pid) noexcept;

// Find the first registered process with `ref_count() > 0` satisfying
// `pred(const Process&)` and return a strong `ProcessHandle`, or an empty
// handle if none matches. `pred` runs under the process-table lock and must
// not sleep or re-enter the process table.
template <typename Pred>
[[nodiscard]] ProcessHandle find_if(Pred&& pred) noexcept {
    using Callable = std::remove_reference_t<Pred>;
    return detail::find_if(
        [](const Process& proc, void* ctx) noexcept -> bool {
            return (*static_cast<Callable*>(ctx))(proc);
        },
        const_cast<void*>(static_cast<const void*>(&pred)));
}

// Visit every registered process (`ref_count() > 0`) while holding the
// process-table lock. If `fn(const Process&)` returns `bool`, returning
// `false` stops traversal early. Callback must not sleep, destroy
// `ProcessHandle`s, or re-enter the process table.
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

// Number of live heap-allocated user processes (`PID >= 1`).
[[nodiscard]] size_t user_process_count() noexcept;

// Capture a snapshot of up to `out.size()` currently registered live processes
// (skipping entries whose ref_count has already dropped to 0) and return the
// number of records written.
[[nodiscard]] size_t snapshot_processes(std::span<uapi::proc_info> out) noexcept;

}  // namespace proc
