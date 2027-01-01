#include "proc/process_manager.h"

#include <atomic>
#include <cstddef>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <string.h>

#include "concurrency/spinlock.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "util/lock_guard.h"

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

        Process* const kproc =
            new (kernel_storage) Process{KERNEL_PID,
                                         "kernel",
                                         ProcessState::Alive,
                                         AddressSpace::borrow_kernel(kernel_pagetable),
                                         {},
                                         {}};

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

    [[nodiscard]] Pid alloc_pid() noexcept {
        SEELE_ASSERT(m_kernel_process != nullptr, "proc: alloc_pid() before init()");
        return m_next_pid.fetch_add(1, std::memory_order_relaxed);
    }

    void register_process(Process& proc, detail::StartCallback on_locked, void* ctx) noexcept {
        SEELE_ASSERT(m_kernel_process != nullptr, "proc: register_process() before init()");
        SEELE_ASSERT(!proc.is_kernel(), "proc: cannot register kernel process (pid 0)");
        LockGuard guard{m_lock};
        if(on_locked != nullptr) {
            on_locked(ctx);
        }
        SEELE_ASSERT(m_processes.insert(ProcessHandle::retain(&proc).leak()),
                     "proc: duplicate pid {}",
                     proc.pid());
    }

    [[nodiscard]] ProcessHandle find(Pid pid) noexcept {
        LockGuard guard{m_lock};
        return ProcessHandle::retain(m_processes.find(pid));
    }

    [[nodiscard]] ProcessHandle find_if(detail::ProcessVisitor pred, void* ctx) noexcept {
        LockGuard guard{m_lock};
        for(Process& proc: m_processes) {
            if(pred(static_cast<const Process&>(proc), ctx)) {
                return ProcessHandle::retain(&proc);
            }
        }
        return {};
    }

    void for_each(detail::ProcessVisitor visitor, void* ctx) const noexcept {
        LockGuard guard{m_lock};
        for(const Process& proc: m_processes) {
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

    [[nodiscard]] ProcessHandle unregister_process(Process& proc) noexcept {
        SEELE_ASSERT(!proc.is_kernel(), "proc: cannot unregister kernel process (pid 0)");
        {
            LockGuard guard{m_lock};
            SEELE_ASSERT(m_processes.find(proc.pid()) == &proc,
                         "proc: unregister_process() called on unregistered process pid {}",
                         proc.pid());
            m_processes.erase(&proc);
        }
        return ProcessHandle::adopt(&proc);
    }

private:
    static_assert(std::atomic<Pid>::is_always_lock_free,
                  "ProcessManager PID atomic must not require libatomic helpers");

    std::atomic<Pid> m_next_pid{1};

    // Guarded by `m_lock`:
    mutable Spinlock m_lock{};
    Process::ManagerTree m_processes{};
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

Pid alloc_pid() noexcept {
    return g_process_manager.alloc_pid();
}

void register_process(Process& proc, StartCallback on_locked, void* ctx) noexcept {
    g_process_manager.register_process(proc, on_locked, ctx);
}

ProcessHandle unregister_process(Process& proc) noexcept {
    return g_process_manager.unregister_process(proc);
}

ProcessHandle find_if(ProcessVisitor pred, void* ctx) noexcept {
    return g_process_manager.find_if(pred, ctx);
}

void for_each(ProcessVisitor visitor, void* ctx) noexcept {
    g_process_manager.for_each(visitor, ctx);
}

}  // namespace detail

void init(Paddr kernel_pagetable) noexcept {
    g_process_manager.init(kernel_pagetable, g_kernel_process_storage);
}

Process* kernel_proc() noexcept {
    return g_process_manager.kernel_process();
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
