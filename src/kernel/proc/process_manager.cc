#include "proc/process_manager.h"

#include <cstddef>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <string.h>

#include "concurrency/lock_guard.h"
#include "concurrency/spinlock.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "fs/vfs.h"

namespace proc {

static_assert(static_cast<uint32_t>(ProcessState::Alive) ==
                      static_cast<uint32_t>(uapi::ProcState::Alive) &&
                  static_cast<uint32_t>(ProcessState::Exiting) ==
                      static_cast<uint32_t>(uapi::ProcState::Exiting) &&
                  static_cast<uint32_t>(ProcessState::Exited) ==
                      static_cast<uint32_t>(uapi::ProcState::Exited),
              "proc::ProcessState must match uapi::ProcState wire encoding");

// Self-contained process-table state and operations. Kept as a reusable class
// inside this translation unit (backed by one file-scope static instance) so
// future multi-table / PID-namespace support can promote it without rewriting
// its internals.
class ProcessManager {
public:
    constexpr ProcessManager() noexcept = default;
    ~ProcessManager() noexcept = default;

    ProcessManager(const ProcessManager&) = delete;
    ProcessManager& operator= (const ProcessManager&) = delete;
    ProcessManager(ProcessManager&&) = delete;
    ProcessManager& operator= (ProcessManager&&) = delete;

    void init(Paddr kernel_pagetable, void* kernel_storage) noexcept {
        SEELE_ASSERT(m_kernel_process == nullptr, "proc: init() called more than once");
        SEELE_ASSERT(!is_null(kernel_pagetable), "proc: null kernel pagetable");

        Process* const kproc = new (kernel_storage)
            Process{KERNEL_PID, AddressSpace::borrow_kernel(kernel_pagetable), "kernel", {}, {}};

        {
            LockGuard guard{m_lock};
            m_kernel_process = kproc;
            SEELE_ASSERT(m_processes.insert(kproc), "proc: duplicate kernel pid");
        }

        LOG_INFO("proc: system process pid {} at {}, pagetable {}",
                 kproc->pid(),
                 vaddr(kproc),
                 kernel_pagetable);
    }

    [[nodiscard]] Process* kernel_process() noexcept {
        SEELE_ASSERT(m_kernel_process != nullptr, "proc: kernel_proc() before init()");
        return m_kernel_process;
    }

    [[nodiscard]] ProcessHandle create_process(vm::UniquePageTable pagetable,
                                               std::string_view name,
                                               RefPtr<fs::Namespace> ns,
                                               RefPtr<fs::Chan> cwd,
                                               UniquePtr<FdTable> fds) noexcept {
        SEELE_ASSERT(m_kernel_process != nullptr, "proc: create_process() before init()");

        if(!ns) {
            ns = fs::root_namespace();
        }
        if(!cwd && ns) {
            cwd = ns->root();
        }

        const Paddr root_pa = pagetable.get();
        AddressSpace space = AddressSpace::own_user(std::move(pagetable));
        Pid pid = 0;
        {
            LockGuard guard{m_lock};
            pid = m_next_pid++;
        }

        Process* const created =
            new Process{pid, std::move(space), name, std::move(ns), std::move(cwd), std::move(fds)};
        {
            LockGuard guard{m_lock};
            SEELE_ASSERT(m_processes.insert(created), "proc: duplicate pid {}", pid);
        }

        LOG_INFO("proc: create user process pid {} name '{}' at {}, pagetable {}",
                 pid,
                 created->name(),
                 vaddr(created),
                 root_pa);

        return ProcessHandle::adopt(created);
    }

    [[nodiscard]] ProcessHandle find(Pid pid) noexcept {
        LockGuard guard{m_lock};
        Process* const proc = m_processes.find(pid);
        if(proc != nullptr && proc->try_retain()) {
            return ProcessHandle::adopt(proc);
        }
        return {};
    }

    [[nodiscard]] ProcessHandle find_if(detail::ProcessVisitor pred, void* ctx) noexcept {
        LockGuard guard{m_lock};
        for(Process& proc: m_processes) {
            if(proc.ref_count() > 0 && pred(static_cast<const Process&>(proc), ctx)) {
                if(proc.try_retain()) {
                    return ProcessHandle::adopt(&proc);
                }
            }
        }
        return {};
    }

    void for_each(detail::ProcessVisitor visitor, void* ctx) const noexcept {
        LockGuard guard{m_lock};
        for(const Process& proc: m_processes) {
            if(proc.ref_count() == 0) {
                continue;
            }
            if(!visitor(proc, ctx)) {
                return;
            }
        }
    }

    [[nodiscard]] size_t process_count() const noexcept {
        LockGuard guard{m_lock};
        return m_processes.size();
    }

    [[nodiscard]] size_t user_process_count() const noexcept {
        LockGuard guard{m_lock};
        const size_t total = m_processes.size();
        return m_kernel_process != nullptr ? total - 1 : total;
    }

    [[nodiscard]] size_t snapshot_processes(std::span<uapi::proc_info> out) const noexcept {
        size_t written = 0;
        LockGuard guard{m_lock};
        for(const Process& proc: m_processes) {
            if(written == out.size()) {
                break;
            }
            if(proc.ref_count() == 0) {
                continue;
            }
            const process_state_snapshot snap = proc.snapshot_state();
            uapi::proc_info& dst = out[written++];
            dst = uapi::proc_info{};
            dst.pid = proc.pid();
            dst.state = static_cast<uint32_t>(snap.state);
            dst.thread_count = static_cast<uint32_t>(snap.thread_count);
            const std::string_view pname = proc.name();
            const size_t copy_len =
                (pname.size() < uapi::PROC_NAME_MAX - 1) ? pname.size() : (uapi::PROC_NAME_MAX - 1);
            if(copy_len > 0) {
                memcpy(dst.name, pname.data(), copy_len);
            }
            dst.name[copy_len] = '\0';
        }
        return written;
    }

    void unregister_process(Process& proc) noexcept {
        SEELE_ASSERT(!proc.is_kernel(), "proc: cannot unregister kernel process (pid 0)");
        LockGuard guard{m_lock};
        SEELE_ASSERT(m_processes.find(proc.pid()) == &proc,
                     "proc: unregister_process() called on unregistered process pid {}",
                     proc.pid());
        m_processes.erase(&proc);
    }

private:
    // Guarded by `m_lock`:
    mutable Spinlock m_lock{};
    Process::ManagerTree m_processes{};
    Pid m_next_pid = 1;
    Process* m_kernel_process = nullptr;
};

static_assert(std::is_trivially_destructible_v<ProcessManager>,
              "ProcessManager must be trivially destructible for static storage");

namespace {

ProcessManager g_process_manager{};

// Kernel-lifetime static backing storage for `PID 0` (avoids spending a heap
// slab page or registering a static `__cxa_atexit` destructor).
alignas(Process) std::byte g_kernel_process_storage[sizeof(Process)]{};

}  // namespace

namespace detail {

ProcessHandle find_if(ProcessVisitor pred, void* ctx) noexcept {
    return g_process_manager.find_if(pred, ctx);
}

void for_each(ProcessVisitor visitor, void* ctx) noexcept {
    g_process_manager.for_each(visitor, ctx);
}

void unregister_process(Process& proc) noexcept {
    g_process_manager.unregister_process(proc);
}

}  // namespace detail

void init(Paddr kernel_pagetable) noexcept {
    g_process_manager.init(kernel_pagetable, g_kernel_process_storage);
}

Process* kernel_proc() noexcept {
    return g_process_manager.kernel_process();
}

ProcessHandle create_process(vm::UniquePageTable pagetable,
                             std::string_view name,
                             RefPtr<fs::Namespace> ns,
                             RefPtr<fs::Chan> cwd,
                             UniquePtr<FdTable> fds) noexcept {
    return g_process_manager.create_process(std::move(pagetable),
                                            name,
                                            std::move(ns),
                                            std::move(cwd),
                                            std::move(fds));
}

ProcessHandle find(Pid pid) noexcept {
    return g_process_manager.find(pid);
}

size_t process_count() noexcept {
    return g_process_manager.process_count();
}

size_t user_process_count() noexcept {
    return g_process_manager.user_process_count();
}

size_t snapshot_processes(std::span<uapi::proc_info> out) noexcept {
    return g_process_manager.snapshot_processes(out);
}

}  // namespace proc
