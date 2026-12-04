#include "proc/syscall.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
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
#include "uapi/syscall_decl.h"
#include "uapi/syscall_table.h"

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

template <typename T>
[[nodiscard]] constexpr Vaddr user_vaddr(uapi::UserPtr<T> ptr) noexcept {
    return vaddr(ptr.raw());
}

template <typename T>
[[nodiscard]] constexpr T de(uint64_t raw) noexcept {
    if constexpr(uapi::detail::is_user_ptr_v<T>) {
        return T{static_cast<uintptr_t>(raw)};
    } else {
        return static_cast<T>(raw);
    }
}

template <typename Ret>
Ret invoke_syscall(Ret (*fn)() noexcept,
                   const trap::trap_frame*) noexcept {
    return fn();
}

template <typename Ret, typename Arg0>
Ret invoke_syscall(Ret (*fn)(Arg0) noexcept,
                   const trap::trap_frame* frame) noexcept {
    return fn(de<Arg0>(frame->a0));
}

template <typename Ret, typename Arg0, typename Arg1>
Ret invoke_syscall(Ret (*fn)(Arg0, Arg1) noexcept,
                   const trap::trap_frame* frame) noexcept {
    return fn(de<Arg0>(frame->a0), de<Arg1>(frame->a1));
}

template <typename Ret, typename Arg0, typename Arg1, typename Arg2>
Ret invoke_syscall(Ret (*fn)(Arg0, Arg1, Arg2) noexcept,
                   const trap::trap_frame* frame) noexcept {
    return fn(de<Arg0>(frame->a0), de<Arg1>(frame->a1),
              de<Arg2>(frame->a2));
}

template <typename Ret, typename Arg0, typename Arg1, typename Arg2, typename Arg3>
Ret invoke_syscall(Ret (*fn)(Arg0, Arg1, Arg2, Arg3) noexcept,
                   const trap::trap_frame* frame) noexcept {
    return fn(de<Arg0>(frame->a0), de<Arg1>(frame->a1),
              de<Arg2>(frame->a2), de<Arg3>(frame->a3));
}

template <typename Ret, typename Arg0, typename Arg1, typename Arg2, typename Arg3,
          typename Arg4>
Ret invoke_syscall(Ret (*fn)(Arg0, Arg1, Arg2, Arg3, Arg4) noexcept,
                   const trap::trap_frame* frame) noexcept {
    return fn(de<Arg0>(frame->a0), de<Arg1>(frame->a1),
              de<Arg2>(frame->a2), de<Arg3>(frame->a3),
              de<Arg4>(frame->a4));
}

template <typename Ret, typename Arg0, typename Arg1, typename Arg2, typename Arg3,
          typename Arg4, typename Arg5>
Ret invoke_syscall(Ret (*fn)(Arg0, Arg1, Arg2, Arg3, Arg4, Arg5) noexcept,
                   const trap::trap_frame* frame) noexcept {
    return fn(de<Arg0>(frame->a0), de<Arg1>(frame->a1),
              de<Arg2>(frame->a2), de<Arg3>(frame->a3),
              de<Arg4>(frame->a4), de<Arg5>(frame->a5));
}

}  // namespace

extern "C" int64_t sys_read(uint64_t fd, uapi::UserPtr<void> buf, size_t count) noexcept {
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
    const Vaddr buf_va = user_vaddr(buf);
    if(!vm::u::contains(buf_va, count)) {
        return uapi::err::FAULT;
    }

    // Clamp the staging chunk within the first user page so a single pre-block
    // permission check guarantees `copy_to_user()` will accept every byte read
    // and an invalid trailing page never swallows input.
    const size_t page_rem =
        riscv::PGSIZE - static_cast<size_t>(to_uint64(buf_va) & (riscv::PGSIZE - 1));
    size_t chunk = (count < READ_STAGE_SIZE) ? count : READ_STAGE_SIZE;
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

extern "C" int64_t sys_write(uint64_t fd, uapi::UserPtr<const void> buf, size_t count) noexcept {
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
    const Vaddr buf_va = user_vaddr(buf);
    if(!vm::u::contains(buf_va, count)) {
        return uapi::err::FAULT;
    }

    const size_t total = (count > MAX_WRITE_BYTES) ? MAX_WRITE_BYTES : count;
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

extern "C" [[noreturn]] void sys_exit() noexcept {
    proc::Thread* const current = current_thread();
    LOG_DEBUG("syscall: user thread tid {} (pid {}) exited",
              current->tid(),
              current->process().pid());

    proc::exit_current_thread();
}

extern "C" [[noreturn]] void sys_exit_group(int64_t status) noexcept {
    proc::Thread* const current = current_thread();
    LOG_DEBUG("syscall: user process pid {} exited with status {}",
              current->process().pid(),
              status);

    proc::exit_current_process(status);
}

extern "C" void sys_sched_yield() noexcept {
    IntrGuard guard{};
    sched::yield();
}

extern "C" uint64_t sys_getpid() noexcept {
    return current_thread()->process().pid();
}

extern "C" uint64_t sys_gettid() noexcept {
    return current_thread()->tid();
}

extern "C" int64_t sys_shutdown(uint16_t code) noexcept {
    if(!power::can_poweroff()) {
        return uapi::err::NODEV;
    }
    power::poweroff(code);
}

extern "C" int64_t sys_close(uint64_t handle) noexcept {
    return current_thread()->process().handles().close(handle) ? 0 : uapi::err::BADF;
}

extern "C" int64_t sys_spawn(uapi::UserPtr<const char> name,
                             size_t name_len,
                             uapi::UserPtr<uint64_t> pid_out) noexcept {
    if(name_len == 0 || name_len >= uapi::PROC_NAME_MAX) {
        return uapi::err::INVAL;
    }

    proc::Process& current_proc = current_thread()->process();
    const Paddr pt = current_proc.pagetable();

    if(pid_out &&
       !vm::u::is_mapped(pt, user_vaddr(pid_out), sizeof(uint64_t), riscv::PTE_R | riscv::PTE_W)) {
        return uapi::err::FAULT;
    }

    char name_buf[uapi::PROC_NAME_MAX]{};
    if(!vm::copy_from_user(pt, name_buf, user_vaddr(name), name_len)) {
        return uapi::err::FAULT;
    }

    std::expected<proc::loaded_user_program, int64_t> loaded =
        proc::load_user_program(std::string_view{name_buf, name_len});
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

    if(pid_out && !vm::copy_to_user(pt, user_vaddr(pid_out), &child_pid, sizeof(child_pid))) {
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

extern "C" int64_t sys_open_process(uint64_t pid) noexcept {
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

extern "C" int64_t sys_wait(uint64_t handle, uapi::UserPtr<uapi::wait_status> status) noexcept {
    proc::Process& current_proc = current_thread()->process();
    const Paddr pt = current_proc.pagetable();

    if(status && !vm::u::is_mapped(pt,
                                   user_vaddr(status),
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
    if(status) {
        const uapi::wait_status out{st.code, st.fault_cause};
        if(!vm::copy_to_user(pt, user_vaddr(status), &out, sizeof(out))) {
            return uapi::err::FAULT;
        }
    }
    return 0;
}

extern "C" int64_t sys_kill(uint64_t handle, int64_t exit_code) noexcept {
    proc::ProcessHandle target =
        current_thread()->process().handles().get<proc::ProcessHandle>(handle);
    if(!target) {
        return uapi::err::BADF;
    }
    target->terminate(exit_code);
    return 0;
}

extern "C" int64_t sys_thread_create(uintptr_t entry_addr,
                                     uintptr_t user_sp_addr,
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

extern "C" int64_t sys_proc_list(uapi::UserPtr<uapi::proc_info> buf, size_t capacity) noexcept {
    if(capacity == 0) {
        return static_cast<int64_t>(proc::process_count());
    }

    const size_t cap = (capacity > PROC_LIST_MAX) ? PROC_LIST_MAX : capacity;
    const size_t bytes = cap * sizeof(uapi::proc_info);
    const Paddr pt = current_pagetable();
    const Vaddr buf_va = user_vaddr(buf);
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

namespace syscall {

void dispatch(trap::trap_frame* frame) noexcept {
    SEELE_ASSERT(frame != nullptr, "syscall::dispatch(nullptr)");

    template for(constexpr auto entry: uapi::SYSCALL_TABLE) {
        if(frame->a7 == entry.NUMBER) {
            if constexpr(std::is_void_v<typename decltype(entry)::traits::return_type>) {
                invoke_syscall(entry.FN, frame);
                frame->a0 = 0;
            } else {
                frame->a0 = static_cast<uint64_t>(invoke_syscall(entry.FN, frame));
            }
            return;
        }
    }

    LOG_WARN("syscall: unknown number {} at sepc={:#018x}", frame->a7, frame->sepc - 4);
    frame->a0 = static_cast<uint64_t>(uapi::err::NOSYS);
}

}  // namespace syscall
