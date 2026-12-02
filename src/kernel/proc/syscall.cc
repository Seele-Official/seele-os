#include "proc/syscall.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "char_device.h"
#include "console.h"
#include "hart.h"
#include "panic.h"
#include "power.h"
#include "riscv.h"
#include "concurrency/intr_guard.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "proc/handle_table.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "proc/user_programs.h"
#include "sched/schedule.h"
#include "uapi/syscall.h"

namespace syscall {
namespace {

constexpr size_t MAX_WRITE_BYTES = 4096;
constexpr size_t READ_STAGE_SIZE = 64;
constexpr size_t WRITE_STAGE_SIZE = 128;
constexpr size_t PROC_LIST_MAX = 64;

[[nodiscard]] proc::Thread* current_thread() noexcept {
    proc::Thread* const current = mycpu()->current;
    SEELE_ASSERT(current != nullptr, "syscall: no current thread");
    return current;
}

[[nodiscard]] Paddr current_pagetable() noexcept {
    return current_thread()->process().pagetable();
}

[[nodiscard]] int64_t sys_read(uint64_t fd, uint64_t buf_addr, uint64_t count) noexcept {
    if(fd != uapi::STDIN_FD) {
        return uapi::err::BADF;
    }
    if(count == 0) {
        return 0;
    }
    CharDevice* const dev = char_device::active();
    if(dev == nullptr) {
        return uapi::err::NODEV;
    }

    const Paddr pt = current_pagetable();
    const Vaddr buf_va = vaddr(buf_addr);
    if(!vm::u::contains(buf_va, count)) {
        return uapi::err::FAULT;
    }

    // Clamp the staging chunk within the first user page so a single pre-block
    // permission check guarantees `copy_to_user()` will accept every byte read
    // and an invalid trailing page never swallows input.
    const size_t page_rem =
        riscv::PGSIZE - static_cast<size_t>(to_uint64(buf_va) & (riscv::PGSIZE - 1));
    size_t chunk = (count < READ_STAGE_SIZE) ? static_cast<size_t>(count) : READ_STAGE_SIZE;
    if(page_rem < chunk) {
        chunk = page_rem;
    }

    if(!vm::u::is_mapped(pt, buf_va, chunk, riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    char stage[READ_STAGE_SIZE]{};
    const size_t received = dev->read(std::span<char>{stage, chunk});
    if(received == 0) {
        return 0;
    }
    if(!vm::copy_to_user(pt, buf_va, stage, received)) {
        return uapi::err::FAULT;
    }
    return static_cast<int64_t>(received);
}

[[nodiscard]] int64_t sys_write(uint64_t fd, uint64_t buf_addr, uint64_t count) noexcept {
    if(fd != uapi::STDOUT_FD && fd != uapi::STDERR_FD) {
        return uapi::err::BADF;
    }
    if(count == 0) {
        return 0;
    }
    CharDevice* const dev = char_device::active();
    if(dev == nullptr) {
        return uapi::err::NODEV;
    }

    const Paddr pt = current_pagetable();
    const Vaddr buf_va = vaddr(buf_addr);
    if(!vm::u::contains(buf_va, count)) {
        return uapi::err::FAULT;
    }

    const size_t total = (count > MAX_WRITE_BYTES) ? MAX_WRITE_BYTES : static_cast<size_t>(count);
    char stage[WRITE_STAGE_SIZE]{};
    size_t done = 0;

    while(done < total) {
        const size_t remaining = total - done;
        const size_t chunk = (remaining < WRITE_STAGE_SIZE) ? remaining : WRITE_STAGE_SIZE;
        if(!vm::copy_from_user(pt, stage, buf_va + done, chunk)) {
            return done > 0 ? static_cast<int64_t>(done) : uapi::err::FAULT;
        }
        const size_t accepted = dev->write(std::span<const char>{stage, chunk});
        done += accepted;
        if(accepted < chunk) {
            break;
        }
    }

    return static_cast<int64_t>(done);
}

[[noreturn]] void sys_exit() noexcept {
    proc::Thread* const current = current_thread();
    LOG_DEBUG("syscall: user thread tid {} (pid {}) exited",
              current->tid(),
              current->process().pid());

    proc::exit_current_thread();
}

[[noreturn]] void sys_exit_group(uint64_t status) noexcept {
    proc::Thread* const current = current_thread();
    const auto code = static_cast<int64_t>(status);
    LOG_DEBUG("syscall: user process pid {} exited with status {}", current->process().pid(), code);

    proc::exit_current_process(code);
}

[[nodiscard]] int64_t sys_sched_yield() noexcept {
    {
        IntrGuard guard{};
        sched::yield();
    }
    return 0;
}

[[nodiscard]] int64_t sys_getpid() noexcept {
    return static_cast<int64_t>(current_thread()->process().pid());
}

[[nodiscard]] int64_t sys_gettid() noexcept {
    return static_cast<int64_t>(current_thread()->tid());
}

[[nodiscard]] int64_t sys_shutdown(uint64_t code) noexcept {
    if(!power::can_poweroff()) {
        return uapi::err::NODEV;
    }
    power::poweroff(static_cast<uint16_t>(code));
}

[[nodiscard]] int64_t sys_close(uint64_t handle) noexcept {
    return current_thread()->process().handles().close(handle) ? 0 : uapi::err::BADF;
}

[[nodiscard]] int64_t sys_spawn(uint64_t name_addr,
                                uint64_t name_len,
                                uint64_t pid_out_addr) noexcept {
    if(name_len == 0 || name_len >= uapi::PROC_NAME_MAX) {
        return uapi::err::INVAL;
    }

    proc::Process& current_proc = current_thread()->process();
    const Paddr pt = current_proc.pagetable();

    if(pid_out_addr != 0 &&
       !vm::u::is_mapped(pt, vaddr(pid_out_addr), sizeof(uint64_t), riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    char name_buf[uapi::PROC_NAME_MAX]{};
    const auto len = static_cast<size_t>(name_len);
    if(!vm::copy_from_user(pt, name_buf, vaddr(name_addr), len)) {
        return uapi::err::FAULT;
    }

    std::expected<proc::loaded_user_program, int64_t> loaded =
        proc::load_user_program(std::string_view{name_buf, len});
    if(!loaded.has_value()) {
        return loaded.error();
    }

    proc::ProcessHandle child = std::move(loaded->process);
    const uint64_t child_pid = child->pid();
    proc::ProcessHandle handle_ref = child;

    const std::optional<proc::Handle> handle = current_proc.handles().insert(std::move(handle_ref));
    if(!handle.has_value()) {
        return uapi::err::MFILE;
    }

    if(pid_out_addr != 0 &&
       !vm::copy_to_user(pt, vaddr(pid_out_addr), &child_pid, sizeof(child_pid))) {
        (void)current_proc.handles().close(*handle);
        return uapi::err::FAULT;
    }

    const std::optional<proc::Tid> tid =
        child->spawn_user_thread(loaded->image.entry, loaded->image.user_sp);
    if(tid.has_value()) {
        LOG_DEBUG("syscall: pid {} spawned '{}' pid {} tid {} as handle {}",
                  current_proc.pid(),
                  child->name(),
                  child_pid,
                  *tid,
                  *handle);
    }

    return static_cast<int64_t>(*handle);
}

[[nodiscard]] int64_t sys_open_process(uint64_t pid) noexcept {
    if(pid == proc::KERNEL_PID) {
        return uapi::err::PERM;
    }

    proc::ProcessHandle target = proc::find(pid);
    if(!target) {
        return uapi::err::SRCH;
    }

    const std::optional<proc::Handle> handle =
        current_thread()->process().handles().insert(std::move(target));
    if(!handle.has_value()) {
        return uapi::err::MFILE;
    }
    return static_cast<int64_t>(*handle);
}

[[nodiscard]] int64_t sys_wait(uint64_t handle, uint64_t status_addr) noexcept {
    proc::Process& current_proc = current_thread()->process();
    const Paddr pt = current_proc.pagetable();

    if(status_addr != 0 && !vm::u::is_mapped(pt,
                                             vaddr(status_addr),
                                             sizeof(uapi::wait_status),
                                             riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    proc::ProcessHandle target = current_proc.handles().get<proc::ProcessHandle>(handle);
    if(!target) {
        return uapi::err::BADF;
    }
    if(target.get() == &current_proc) {
        return uapi::err::INVAL;
    }

    const proc::exit_status st = target->wait();
    if(status_addr != 0) {
        const uapi::wait_status out{st.code, st.fault_cause};
        if(!vm::copy_to_user(pt, vaddr(status_addr), &out, sizeof(out))) {
            return uapi::err::FAULT;
        }
    }
    return 0;
}

[[nodiscard]] int64_t sys_kill(uint64_t handle, uint64_t exit_code) noexcept {
    proc::ProcessHandle target =
        current_thread()->process().handles().get<proc::ProcessHandle>(handle);
    if(!target) {
        return uapi::err::BADF;
    }
    target->terminate(static_cast<int64_t>(exit_code));
    return 0;
}

[[nodiscard]] int64_t sys_thread_create(uint64_t entry_addr,
                                        uint64_t user_sp_addr,
                                        uint64_t arg) noexcept {
    if((entry_addr & 1ull) != 0 || user_sp_addr < 16 || (user_sp_addr % 16) != 0) {
        return uapi::err::INVAL;
    }

    proc::Process& current_proc = current_thread()->process();
    const Paddr pt = current_proc.pagetable();
    const Vaddr entry_va = vaddr(entry_addr);
    const Vaddr stack_va = vaddr(user_sp_addr);

    if(!vm::u::translate(pt, entry_va, riscv::PTE_R | riscv::PTE_X).has_value()) {
        return uapi::err::FAULT;
    }
    if(!vm::u::is_mapped(pt, stack_va - 16, 16, riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    const std::optional<proc::Tid> tid = current_proc.spawn_user_thread(entry_va, stack_va, arg);
    if(!tid.has_value()) {
        return uapi::err::INVAL;
    }
    return static_cast<int64_t>(*tid);
}

[[nodiscard]] int64_t sys_proc_list(uint64_t buf_addr, uint64_t capacity) noexcept {
    if(capacity == 0) {
        return static_cast<int64_t>(proc::process_count());
    }

    const size_t cap = (capacity > PROC_LIST_MAX) ? PROC_LIST_MAX : static_cast<size_t>(capacity);
    const size_t bytes = cap * sizeof(uapi::proc_info);
    const Paddr pt = current_pagetable();
    const Vaddr buf_va = vaddr(buf_addr);
    if(!vm::u::is_mapped(pt, buf_va, bytes, riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    uapi::proc_info stage[PROC_LIST_MAX]{};
    const size_t count = proc::snapshot_processes(std::span<uapi::proc_info>{stage, cap});
    if(count > 0 && !vm::copy_to_user(pt, buf_va, stage, count * sizeof(uapi::proc_info))) {
        return uapi::err::FAULT;
    }
    return static_cast<int64_t>(count);
}

}  // namespace

void dispatch(trap::trap_frame* frame) noexcept {
    SEELE_ASSERT(frame != nullptr, "syscall::dispatch(nullptr)");

    int64_t result = 0;
    switch(frame->a7) {
        case uapi::sys::READ: result = sys_read(frame->a0, frame->a1, frame->a2); break;
        case uapi::sys::WRITE: result = sys_write(frame->a0, frame->a1, frame->a2); break;
        case uapi::sys::EXIT: sys_exit();
        case uapi::sys::EXIT_GROUP: sys_exit_group(frame->a0);
        case uapi::sys::SCHED_YIELD: result = sys_sched_yield(); break;
        case uapi::sys::GETPID: result = sys_getpid(); break;
        case uapi::sys::GETTID: result = sys_gettid(); break;
        case uapi::sys::SHUTDOWN: result = sys_shutdown(frame->a0); break;
        case uapi::sys::CLOSE: result = sys_close(frame->a0); break;
        case uapi::sys::SPAWN: result = sys_spawn(frame->a0, frame->a1, frame->a2); break;
        case uapi::sys::OPEN_PROCESS: result = sys_open_process(frame->a0); break;
        case uapi::sys::WAIT: result = sys_wait(frame->a0, frame->a1); break;
        case uapi::sys::KILL: result = sys_kill(frame->a0, frame->a1); break;
        case uapi::sys::THREAD_CREATE:
            result = sys_thread_create(frame->a0, frame->a1, frame->a2);
            break;
        case uapi::sys::PROC_LIST: result = sys_proc_list(frame->a0, frame->a1); break;
        default:
            LOG_WARN("syscall: unknown number {} at sepc={:#018x}", frame->a7, frame->sepc - 4);
            result = uapi::err::NOSYS;
            break;
    }

    frame->a0 = static_cast<uint64_t>(result);
}

}  // namespace syscall
